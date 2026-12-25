// McPatch: busca y descarga add-ons (.mcpack/.mcaddon/.mcworld).
// Fuentes: catalogo en GitHub (HTTPS, sin PC) o servidor propio en la red local.
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>
#include <atomic>
#include <thread>
#include <mutex>

#include "platform.h"
#include "gfx.h"
#include "net.h"
#include "sha1.h"
#include "install.h"

static void crumb(const char *what);
#define MAX_ITEMS 4800  // el catalogo mide ~4300 packs; mas grande gasta memoria de sobra (cada Item pesa ~1 KB y hay 4 copias)
#define MAX_JSON (3 * 1024 * 1024)  // el catalogo pesa ~2 MB (ver build_catalog.py); 8 MB reservaba memoria de mas
#ifndef AUTO_CHECK_MS
#define AUTO_CHECK_MS (10ull * 60ull * 1000ull)  // revisa GitHub solo cada 10 min en la lista
#endif

// Lo define el Makefile con tu repositorio de GitHub; se puede cambiar con /data/mcpatch/source.txt
#ifndef APP_VERSION
#define APP_VERSION "1.00"
#endif
#ifndef CATALOG_URL
#define CATALOG_URL "https://raw.githubusercontent.com/OWNER/REPO/main/catalog.json"
#endif

enum Screen { S_LIST, S_KEYBOARD, S_SETTINGS, S_INSTALL, S_DETAIL, S_FILTER, S_SPLASH, S_HELP, S_PREFS, S_UPLOAD };
enum Mode { M_GITHUB = 0, M_LAN = 1 };

// Colores
static uint32_t C_BG, C_BG2, C_PANEL, C_SEL, C_TEXT, C_DIM, C_ACCENT, C_ACC2, C_OK, C_ERR, C_BAR;

struct App {
    Screen scr;
    Server srv;
    int mode;
    char catalogUrl[300];
    Item *cat;
    int catN;
    bool catLoaded;
    Item items[MAX_ITEMS];
    int n, sel, top;             // top = primera FILA visible de la cuadricula
    int page, pages, sort;       // pagina actual / total (modo PC) y orden
    int catSel, kcat;            // categoria aplicada / elegida en el teclado (0 = todas)
    char query[40];
    char status[260];
    uint32_t statusCol;
    bool busy;
    uint64_t jobStart;
    // descarga en curso
    char dlName[96];
    long dlDone, dlTotal;
    // teclado
    int kr, kc;
    char kbuf[40];
    // ajustes
    int field;
    Server edit;
    int editMode;
};

static App A;
static char g_updHint[48] = "";   // "Nueva version X (L3)" cuando la app encontro una actualizacion
static bool g_catSilent = false;  // recarga automatica del catalogo (sin ventana, sin molestar)
static bool g_updSilent = false;  // la busqueda de version corre sin ventana (al abrir la app)

// ---------- pantalla "Instalar en Minecraft" ----------
#define MAX_PACKS 120
struct PackRow {
    char file[128];
    long size;
    bool isMcpack, isAddon;
    int addonN;   // .mcaddon: packs que trae
    McPack info;  // .mcpack: su manifest; .mcaddon: resumen (kind PK_BEH = instalable, min_engine mas alta, types = BP+RP)
};
enum Modal { MD_NONE, MD_NOGAME, MD_VERSION, MD_REPLACE, MD_DONE, MD_ERROR, MD_DELETE, MD_DELALL };
struct Inst {
    PackRow *rows;
    int n, sel, top;
    int modal;
    char line[8][220];
    int nlines;
    McTargets tg;
    int consoleVer[3];
    bool haveVer;
    bool installing; bool resumeOk;
};
static Inst I;

static const char *KB_ROWS[4] = {"abcdefghij", "klmnopqrst", "uvwxyz0123", "456789'-_."};

// ---------- miniaturas: un hilo las baja del servidor (/thumb) sin frenar la pantalla ----------
#define MAX_THUMBS 72
#define THUMB_LIST 128   // tamano que se pide para las tarjetas
#define THUMB_BIG 256    // tamano para la pantalla de detalle
struct Thumb { char id[24]; int size; int w, h; uint32_t *px; int stamp; };
struct ThReq { char id[24]; int size; Server srv; bool gh; char url[420]; };
static Thumb g_th[MAX_THUMBS];
static int g_thN = 0, g_thStamp = 0;
static ThReq g_thQ[64];
static int g_thQN = 0;
static bool g_thWorker = false;
static std::mutex g_thMx;

static Thumb *th_find(const char *id, int size) {
    for (int i = 0; i < g_thN; i++)
        if (g_th[i].size == size && !strcmp(g_th[i].id, id)) return &g_th[i];
    return NULL;
}

static void th_store(const char *id, int size, int w, int h, uint32_t *px) {
    std::lock_guard<std::mutex> lk(g_thMx);
    int slot = g_thN;
    if (g_thN < MAX_THUMBS) g_thN++;
    else {
        slot = 0;
        for (int i = 1; i < g_thN; i++) if (g_th[i].stamp < g_th[slot].stamp) slot = i;
        free(g_th[slot].px);
    }
    Thumb &t = g_th[slot];
    snprintf(t.id, sizeof(t.id), "%s", id);
    t.size = size; t.w = w; t.h = h; t.px = px; t.stamp = ++g_thStamp;
}

static void th_worker() {
    for (;;) {
        ThReq r;
        bool have = false;
        {
            std::lock_guard<std::mutex> lk(g_thMx);
            if (g_thQN > 0) {
                r = g_thQ[0];
                memmove(&g_thQ[0], &g_thQ[1], sizeof(ThReq) * (size_t)(g_thQN - 1));
                g_thQN--;
                have = true;
            }
        }
        if (!have) { plat_sleep_ms(15); continue; }
        char path[80], err[100];
        char enc[48];
        urlenc(r.id, enc, sizeof(enc));
        snprintf(path, sizeof(path), "/thumb/%s?s=%d", enc, r.size);
        char *buf = NULL;
        long len = 0;
        uint32_t *px = NULL;
        int w = 0, h = 0;
        if (r.gh) {  // catalogo de GitHub: archivo .t96 = 96x96 RGB565 sin cabecera
            int st = fetch(r.url, &buf, &len, 30000, NULL, NULL, NULL, err, sizeof(err));
            int tw = len == 96 * 96 * 2 ? 96 : (len == 160 * 90 * 2 ? 160 : 0), th = len == 96 * 96 * 2 ? 96 : 90;
            if (st == 200 && tw) {
                px = (uint32_t *)malloc((size_t)tw * th * 4);
                if (px) {
                    for (int i = 0; i < tw * th; i++) {
                        unsigned v = (unsigned char)buf[i * 2] | ((unsigned char)buf[i * 2 + 1] << 8);
                        int r5 = (v >> 11) & 31, g6 = (v >> 5) & 63, b5 = v & 31;
                        px[i] = RGB((r5 << 3) | (r5 >> 2), (g6 << 2) | (g6 >> 4), (b5 << 3) | (b5 >> 2));
                    }
                    w = tw; h = th;
                }
            }
        } else if (http_get(r.srv, path, &buf, &len, 8 + 256 * 256 * 4, NULL, NULL, NULL, err, sizeof(err)) == 200 &&
            len >= 8 && !memcmp(buf, "MCT1", 4)) {
            w = (unsigned char)buf[4] | ((unsigned char)buf[5] << 8);
            h = (unsigned char)buf[6] | ((unsigned char)buf[7] << 8);
            if (w > 0 && h > 0 && w <= 256 && h <= 256 && len == 8 + (long)w * h * 4) {
                px = (uint32_t *)malloc((size_t)w * h * 4);
                if (px) memcpy(px, buf + 8, (size_t)w * h * 4);
            }
        }
        free(buf);
        th_store(r.id, r.size, px ? w : 0, px ? h : 0, px);  // px NULL = no hay imagen (no se vuelve a pedir)
    }
}

static void th_request(const char *id, int size, const char *url = NULL) {
    std::lock_guard<std::mutex> lk(g_thMx);
    if (th_find(id, size)) return;
    for (int i = 0; i < g_thQN; i++)
        if (g_thQ[i].size == size && !strcmp(g_thQ[i].id, id)) return;
    if (g_thQN >= 64) return;
    snprintf(g_thQ[g_thQN].id, sizeof(g_thQ[g_thQN].id), "%s", id);
    g_thQ[g_thQN].size = size;
    g_thQ[g_thQN].srv = A.srv;
    g_thQ[g_thQN].gh = url != NULL;
    snprintf(g_thQ[g_thQN].url, sizeof(g_thQ[g_thQN].url), "%s", url ? url : "");
    g_thQN++;
    if (!g_thWorker) {
        g_thWorker = true;
        try { std::thread(th_worker).detach(); } catch (...) { g_thWorker = false; }
    }
}

static void th_clear_queue() {
    std::lock_guard<std::mutex> lk(g_thMx);
    g_thQN = 0;
}

// Dibuja la miniatura (de d x d) si ya llego; si no, un recuadro de color con la inicial. Devuelve true si hay imagen.
static bool draw_thumb(int x, int y, int d, const Item &it, int want) {
    bool drawn = false;
    bool gh = A.mode == M_GITHUB && it.img[0];       // miniatura del catalogo de GitHub (una sola medida)
    bool lan = A.mode == M_LAN && it.th;
    const char *key = gh ? it.img : it.id;
    if (gh) want = THUMB_LIST;
    if (gh || lan) {
        std::lock_guard<std::mutex> lk(g_thMx);
        Thumb *t = th_find(key, want);
        if (!t || !t->px) t = th_find(key, THUMB_LIST);  // mientras llega la grande, se usa la chica
        if (t && t->px) { t->stamp = ++g_thStamp; blit_scaled(x, y, d, t->px, t->w, t->h); drawn = true; }
    }
    if (!drawn) {
        unsigned hsh = 7;
        for (const char *c = it.name; *c; c++) hsh = hsh * 31 + (unsigned char)*c;
        fill(x, y, d, d, RGB(40 + hsh % 40, 60 + (hsh >> 8) % 50, 50 + (hsh >> 16) % 50));
        char ch[2] = {it.name[0] >= 'a' && it.name[0] <= 'z' ? (char)(it.name[0] - 32) : (it.name[0] ? it.name[0] : '?'), 0};
        int sc = d >= 200 ? 12 : 6;
        text(x + (d - 8 * sc) / 2, y + (d - 16 * sc) / 2, ch, sc, C_DIM);
        if (gh || lan) {
            bool asked;
            { std::lock_guard<std::mutex> lk(g_thMx); asked = th_find(key, want) != NULL; }
            if (!asked) {
                if (gh) {
                    char rel[48], url[420];
                    snprintf(rel, sizeof(rel), "thumbs/%s.t96", it.img);
                    resolve_url(A.catalogUrl, rel, url, sizeof(url));
                    th_request(key, want, url);
                } else th_request(key, want);
            }
        }
    } else if (want == THUMB_BIG && lan) {
        bool have;
        { std::lock_guard<std::mutex> lk(g_thMx); Thumb *t = th_find(it.id, THUMB_BIG); have = t && t->px; }
        if (!have) th_request(it.id, THUMB_BIG);
    }
    return drawn;
}

// ---------- categorias (las pide la app al servidor; 0 = todas) ----------
#define MAX_CATS 12
struct Cat { char id[12]; char name[32]; };
static Cat g_cats[MAX_CATS];
static int g_catN = 0;
static bool g_catsTried = false;

// ---------- pantalla de detalle ----------
#define DLINES 120
#define DCOLS 78
static Item g_det;                 // el add-on abierto
static char g_dVer[64];
static char g_dl[DLINES][96];      // descripcion ya partida en lineas
static int g_dN = 0, g_dTop = 0;

static void wrap_desc(const char *s, int cols) {
    g_dN = 0;
    g_dTop = 0;
    char line[100], word[100];
    int ll = 0, wl = 0;
    auto flush = [&]() {
        if (g_dN < DLINES) { line[ll] = 0; snprintf(g_dl[g_dN], sizeof(g_dl[0]), "%s", line); }
        g_dN++;
        ll = 0;
    };
    auto endword = [&]() {
        if (!wl) return;
        if (ll && ll + 1 + wl > cols) flush();
        if (ll) line[ll++] = ' ';
        memcpy(line + ll, word, (size_t)wl);
        ll += wl;
        wl = 0;
    };
    for (const char *p = s; *p; p++) {
        if (*p == '\n') { endword(); flush(); }
        else if (*p == ' ') endword();
        else {
            if (wl >= cols) endword();
            word[wl++] = *p;
        }
    }
    endword();
    if (ll) flush();
    if (g_dN > DLINES) g_dN = DLINES;
}

// ---------- utilidades ----------

static void mkdir_p(const char *dir) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", dir);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    }
    mkdir(tmp, 0777);
}

static void set_status(uint32_t col, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_status(uint32_t col, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(A.status, sizeof(A.status), fmt, ap);
    va_end(ap);
    A.statusCol = col;
}

static void fmt_size(long b, char *out, size_t cap) {
    if (b <= 0) snprintf(out, cap, "?");
    else if (b < 1024) snprintf(out, cap, "%ld B", b);
    else if (b < 1024 * 1024) snprintf(out, cap, "%.1f KB", b / 1024.0);
    else if (b < 1024L * 1024 * 1024) snprintf(out, cap, "%.1f MB", b / 1048576.0);
    else snprintf(out, cap, "%.2f GB", b / 1073741824.0);
}

// ---------- configuración ----------

static void config_path(char *out, size_t cap) { snprintf(out, cap, "%s/config.txt", plat_data_dir()); }

static bool config_load() {
    char p[300];
    config_path(p, sizeof(p));
    FILE *f = fopen(p, "r");
    if (!f) return false;
    int a, b, c, d, port, mode = 0;
    int k = fscanf(f, "%d.%d.%d.%d:%d %d", &a, &b, &c, &d, &port, &mode);
    fclose(f);
    if (k < 5) return false;
    A.srv.ip[0] = a; A.srv.ip[1] = b; A.srv.ip[2] = c; A.srv.ip[3] = d; A.srv.port = port;
    A.mode = (k >= 6 && mode == M_LAN) ? M_LAN : M_GITHUB;
    return true;
}

static void config_save() {
    char p[300];
    mkdir_p(plat_data_dir());
    config_path(p, sizeof(p));
    FILE *f = fopen(p, "w");
    if (!f) { set_status(C_ERR, "No se pudo guardar la configuracion en %s", p); return; }
    fprintf(f, "%d.%d.%d.%d:%d\n%d\n", A.srv.ip[0], A.srv.ip[1], A.srv.ip[2], A.srv.ip[3], A.srv.port, A.mode);
    fclose(f);
}

// Catalogo: el del Makefile, o el de /data/mcpatch/source.txt (primera linea) si existe.
static void source_load() {
    snprintf(A.catalogUrl, sizeof(A.catalogUrl), "%s", CATALOG_URL);
    char p[300];
    snprintf(p, sizeof(p), "%s/source.txt", plat_data_dir());
    FILE *f = fopen(p, "r");
    if (!f) return;
    char line[300];
    if (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r' || line[l - 1] == ' ')) line[--l] = 0;
        if (!strncmp(line, "http", 4)) snprintf(A.catalogUrl, sizeof(A.catalogUrl), "%s", line);
    }
    fclose(f);
}

// ---------- dibujo ----------

// ---------- filtros (tipo / version de Minecraft) y tema de color ----------
static int g_fType = 0;       // 0 todos, 1 texturas, 2 addons, 3 otros
static char g_fVer[12] = "";  // "" = todas las versiones; si no, grupo "1.21"
static int g_theme = 0;       // indice en THEMES
static int g_fSort = 0;       // orden en modo GitHub
static int g_fSet = 0;        // 0 todos, 1 favoritos, 2 descargados
static bool g_autoInst = false;  // bajar e instalar en un paso
static int g_fRow = 0;        // fila elegida en el menu de filtros
static char g_verList[40][12];  // grupos de version que existen en el catalogo, de la mas nueva a la mas vieja
static int g_verN = 0;
static const char *TYPE_LABEL[4] = {"Todos", "Texturas", "Addons", "Otros"};
static const char *GSORT_LABEL[5] = {"Popular", "Mas descargados", "Recien actualizado", "Nombre A-Z", "Mas pesados"};
static const char *SET_LABEL[5] = {"Todos", "Solo favoritos", "Solo descargados", "Novedades (lo ultimo)", "Populares (mas bajados)"};
#define SECTION_MAX 60   // cuantos packs muestran Novedades y Populares
static int g_sortEff = 0;
static void install_rescan();
static void install_begin(bool, bool);
#define NTHEMES 14
struct ThemeDef { const char *name; int bg[3], bg2[3], panel[3], sel[3], text[3], dim[3], acc[3], acc2[3], bar[3]; int pat; };  // pat: 0 liso, 1 gotico, 2 y2k, 3 drip, 4 tablero
static const ThemeDef THEMES[NTHEMES] = {
    {"Esmeralda", {8, 20, 15}, {14, 38, 29}, {20, 44, 35}, {30, 98, 68}, {236, 248, 240}, {130, 172, 152}, {64, 224, 150}, {250, 214, 90}, {42, 78, 63}},
    {"Nether", {22, 6, 8}, {48, 12, 10}, {50, 17, 16}, {132, 36, 24}, {255, 240, 226}, {192, 142, 122}, {255, 122, 40}, {255, 204, 72}, {96, 42, 36}},
    {"Oceano", {4, 14, 28}, {8, 36, 62}, {12, 38, 66}, {14, 102, 142}, {234, 250, 255}, {120, 166, 192}, {40, 214, 236}, {180, 244, 255}, {30, 72, 104}},
    {"Amatista", {14, 8, 26}, {34, 14, 58}, {36, 21, 64}, {100, 46, 176}, {246, 238, 255}, {162, 142, 198}, {192, 124, 255}, {255, 124, 204}, {68, 46, 114}},
    {"Oro negro", {8, 8, 8}, {26, 21, 10}, {30, 26, 18}, {96, 74, 14}, {250, 244, 226}, {172, 162, 132}, {255, 200, 40}, {255, 238, 154}, {76, 66, 34}},
    {"Hielo", {10, 14, 20}, {28, 38, 52}, {32, 43, 58}, {62, 96, 136}, {255, 255, 255}, {152, 168, 188}, {200, 228, 255}, {120, 192, 255}, {56, 72, 94}},
    {"Gotico", {6, 4, 8}, {30, 8, 16}, {26, 14, 20}, {100, 18, 36}, {240, 232, 236}, {164, 144, 154}, {222, 40, 70}, {208, 208, 224}, {74, 32, 44}, 1},
    {"Y2K", {26, 10, 54}, {104, 26, 116}, {52, 22, 94}, {150, 40, 170}, {255, 246, 255}, {206, 176, 236}, {255, 84, 198}, {96, 242, 255}, {100, 58, 154}, 2},
    {"Drip", {6, 8, 6}, {14, 24, 10}, {18, 27, 16}, {40, 98, 26}, {236, 255, 230}, {152, 184, 142}, {100, 255, 66}, {228, 255, 92}, {42, 68, 36}, 3},
    {"Sangre", {8, 4, 4}, {34, 6, 8}, {32, 14, 14}, {116, 16, 22}, {255, 236, 232}, {194, 144, 140}, {240, 26, 46}, {255, 136, 116}, {88, 30, 30}, 3},
    {"Llamas", {14, 4, 2}, {40, 10, 4}, {44, 16, 10}, {150, 44, 10}, {255, 244, 230}, {204, 154, 124}, {255, 130, 30}, {255, 220, 80}, {100, 42, 24}, 5},
    {"Vaporwave", {22, 8, 48}, {70, 16, 100}, {40, 18, 80}, {130, 40, 170}, {255, 244, 255}, {204, 172, 232}, {255, 90, 200}, {90, 240, 255}, {90, 56, 150}, 6},
    {"Bloques", {24, 36, 70}, {70, 110, 170}, {44, 40, 32}, {84, 128, 48}, {250, 250, 240}, {196, 196, 172}, {110, 200, 60}, {240, 200, 80}, {84, 72, 52}, 7},
    {"Punk", {10, 10, 12}, {22, 22, 30}, {28, 26, 34}, {124, 20, 104}, {255, 255, 255}, {180, 172, 194}, {255, 48, 164}, {255, 255, 255}, {74, 62, 88}, 4},
};
#define C3(a) RGB((a)[0], (a)[1], (a)[2])

static void apply_theme(int t) {
    g_theme = t < 0 || t >= NTHEMES ? 0 : t;
    const ThemeDef &d = THEMES[g_theme];
    C_BG = C3(d.bg); C_BG2 = C3(d.bg2); C_PANEL = C3(d.panel); C_SEL = C3(d.sel);
    C_TEXT = C3(d.text); C_DIM = C3(d.dim); C_ACCENT = C3(d.acc); C_ACC2 = C3(d.acc2);
    C_BAR = C3(d.bar); C_OK = C3(d.acc2); C_ERR = RGB(255, 100, 90);
}

// ---------- fondos con dibujo (gotico, y2k, drip, tablero): se pintan una vez por tema y se copian en cada cuadro ----------
static uint32_t *g_bg = NULL;
static int g_bgTheme = -1;
static unsigned g_rs = 1;
static unsigned rnd() { g_rs = g_rs * 1664525u + 1013904223u; return g_rs >> 8; }
static int isqrt_i(int v) { int r = 0; while ((r + 1) * (r + 1) <= v) r++; return r; }
static void fcircle(int cx, int cy, int r, uint32_t c) {
    for (int dy = -r; dy <= r; dy++) { int dx = isqrt_i(r * r - dy * dy); fill(cx - dx, cy + dy, dx * 2 + 1, 1, c); }
}
static void ring(int cx, int cy, int r, int th, uint32_t c) {
    for (int dy = -r; dy <= r; dy++) {
        int o = isqrt_i(r * r - dy * dy);
        int ri = r - th, in = (dy > -ri && dy < ri) ? isqrt_i(ri * ri - dy * dy) : -1;
        if (in < 0) fill(cx - o, cy + dy, o * 2 + 1, 1, c);
        else { fill(cx - o, cy + dy, o - in, 1, c); fill(cx + in + 1, cy + dy, o - in, 1, c); }
    }
}
static void sparkle(int cx, int cy, int r, uint32_t c) {
    for (int k = 0; k <= r; k++) {
        int w = (r - k) / 4 + 1;
        fill(cx - k, cy - w / 2, 1, w, c); fill(cx + k, cy - w / 2, 1, w, c);
        fill(cx - w / 2, cy - k, w, 1, c); fill(cx - w / 2, cy + k, w, 1, c);
    }
}
static void gothic_arch(int cx, int yb, int w, uint32_t c) {  // arco apuntado: ancho w, arranca en yb
    int hw = w / 2, apex = yb - (w * 866) / 1000;
    for (int y = apex; y <= yb; y++) {
        int dy = yb - y, s = isqrt_i(w * w - dy * dy);
        fill(cx + hw - s, y, 3, 1, c);
        fill(cx - hw + s - 2, y, 3, 1, c);
    }
    fill(cx - hw, yb, 3, 150, c);
    fill(cx + hw - 2, yb, 3, 150, c);
}
#include "anim.h"
static bool g_animBg = true;  // fondo animado (se puede quitar en Preferencias)

static void build_bg() {
    if (!g_bg) g_bg = (uint32_t *)malloc((size_t)SCREEN_W * SCREEN_H * 4);
    if (!g_bg) { g_bgTheme = g_theme; return; }
    uint32_t *save = FB;
    FB = g_bg;
    fill_vgrad(0, 0, SCREEN_W, SCREEN_H, C_BG, C_BG2);
    int pat = THEMES[g_theme].pat;
    g_rs = 12345;
    if (pat >= 5) {  // llamas / vaporwave / bloques: cuadro quieto (con animacion se pinta aparte en cada cuadro)
        anim_draw(pat, 0, true);
    } else if (pat == 1) {  // gotico: ventanas de arco apuntado en ladrillo + rosetones
        uint32_t c1 = mix(C_BG2, C_ACCENT, 40), c2 = mix(C_BG2, C_ACCENT, 24);
        for (int j = -1; j < 6; j++)
            for (int i = -1; i < 14; i++) {
                int cx = i * 170 + ((j & 1) ? 85 : 0), yb = j * 230 + 150;
                gothic_arch(cx, yb, 120, c1);
                gothic_arch(cx, yb + 14, 84, c2);
                ring(cx, yb - 36, 15, 3, c1);
                fill(cx - 1, yb - 90, 3, 38, c2);
            }
    } else if (pat == 2) {  // y2k: rejilla, burbujas y destellos
        uint32_t g = mix(C_BG2, C_ACC2, 12);
        for (int x = 0; x < SCREEN_W; x += 60) fill(x, 0, 2, SCREEN_H, g);
        for (int y = 0; y < SCREEN_H; y += 60) fill(0, y, SCREEN_W, 2, g);
        for (int i = 0; i < 9; i++) ring(rnd() % SCREEN_W, rnd() % SCREEN_H, 30 + rnd() % 70, 3, mix(C_BG2, C_ACC2, 26));
        for (int i = 0; i < 46; i++) {
            int r = 8 + rnd() % 18;
            sparkle(rnd() % SCREEN_W, rnd() % SCREEN_H, r, (i & 1) ? mix(C_BG2, C_TEXT, 70) : mix(C_BG2, C_ACC2, 75));
        }
    } else if (pat == 3) {  // drip: baba que cuelga de la cabecera + manchas
        uint32_t col = mix(C_ACCENT, C_BG, 52), hi = mix(col, C_TEXT, 30);
        for (int i = 0; i < 16; i++) fcircle(rnd() % SCREEN_W, 200 + rnd() % 760, 6 + rnd() % 26, mix(C_BG2, C_ACCENT, 9));
        fill(0, 90, SCREEN_W, 10, col);
        for (int x = 4; x < SCREEN_W - 20;) {
            int w = 10 + rnd() % 18, len = 12 + rnd() % 44;
            fill(x, 100, w, len, col);
            fcircle(x + w / 2, 100 + len, w / 2 + 2, col);
            fill(x + 3, 100, 3, len - 4, hi);
            x += w + 14 + rnd() % 56;
        }
        for (int i = 0; i < 40; i++) fcircle(rnd() % SCREEN_W, 150 + rnd() % 800, 2 + rnd() % 4, mix(C_BG2, C_ACCENT, 22));
    } else if (pat == 4) {  // tablero punk
        uint32_t c = mix(C_BG, C_ACCENT, 15);
        for (int y = 0; y < SCREEN_H; y += 54)
            for (int x = 0; x < SCREEN_W; x += 54)
                if (((x / 54) + (y / 54)) & 1) fill(x, y, 54, 54, c);
    }
    FB = save;
    g_bgTheme = g_theme;
}

#include "filters.h"

static void ui_path(char *out, size_t cap) { snprintf(out, cap, "%s/ui.txt", plat_data_dir()); }

static void ui_save() {
    char p[300];
    ui_path(p, sizeof(p));
    FILE *f = fopen(p, "w");
    if (!f) return;
    fprintf(f, "%d %s %d %d %d\n", g_fType, g_fVer[0] ? g_fVer : "-", g_theme, g_fSort, g_fSet);
    fclose(f);
}

static void ui_load() {
    char p[300], v[16] = "-";
    int t = 0, th = 0, so = 0, st = 0;
    ui_path(p, sizeof(p));
    FILE *f = fopen(p, "r");
    if (f) {
        int nf = fscanf(f, "%d %15s %d %d %d", &t, v, &th, &so, &st);
        if (nf >= 2) {
            if (nf >= 5) { g_fSort = so < 0 || so > 4 ? 0 : so; g_fSet = st < 0 || st > 4 ? 0 : st; }
            g_fType = t < 0 || t > 3 ? 0 : t;
            snprintf(g_fVer, sizeof(g_fVer), "%s", v[0] == '-' ? "" : v);
        }
        fclose(f);
    }
    apply_theme(th);
}

static void draw_header(const char *title) {
    fill_vgrad(0, 0, SCREEN_W, 90, mix(C_PANEL, C_ACCENT, 28), C_PANEL);
    fill(0, 86, SCREEN_W, 4, C_BAR);
    fill(0, 86, 420, 4, C_ACCENT);
    fill(420, 86, 140, 4, C_ACC2);
    // logo: bloque con tapa y sombra
    fill(34, 22, 48, 48, C_BG);
    fill(38, 26, 40, 40, C_ACCENT);
    fill(38, 26, 40, 12, C_ACC2);
    fill(38, 54, 40, 12, mix(C_ACCENT, C_BG, 35));
    text(103, 29, title, 3, C_BG);       // sombra
    text(100, 26, title, 3, C_TEXT);
    char s[96];
    if (g_updHint[0]) snprintf(s, sizeof(s), "%s", g_updHint);
    else if (A.mode == M_GITHUB) snprintf(s, sizeof(s), "Fuente: GitHub");
    else snprintf(s, sizeof(s), "Fuente: PC %d.%d.%d.%d:%d", A.srv.ip[0], A.srv.ip[1], A.srv.ip[2], A.srv.ip[3], A.srv.port);
    int w = text_w(s, 2) + 28;
    fill(SCREEN_W - 44 - w, 20, w + 8, 48, mix(C_BG, C_ACCENT, 50));
    fill(SCREEN_W - 40 - w, 24, w, 40, g_updHint[0] ? C_ACCENT : mix(C_PANEL, C_ACCENT, 30));
    text(SCREEN_W - 26 - w, 34, s, 2, g_updHint[0] ? C_BG : C_TEXT);
}

// Pie con chips de botones: "X: instalar | Cuad: borrar" -> [X] instalar  [Cuad] borrar
static void draw_footer(const char *hints0) {
    char hbuf[400];
    snprintf(hbuf, sizeof(hbuf), "%s", tr(hints0));
    const char *hints = hbuf;
    fill_vgrad(0, SCREEN_H - 120, SCREEN_W, 120, C_PANEL, mix(C_PANEL, C_BG, 60));
    fill(0, SCREEN_H - 120, SCREEN_W, 2, C_BAR);
    fill(0, SCREEN_H - 120, 420, 2, C_ACCENT);
    text(40, SCREEN_H - 108, A.status, 2, A.statusCol, 115);
    int x = 40, y = SCREEN_H - 58;
    const char *p = hints;
    while (*p) {
        const char *e = strstr(p, " | ");
        int len = e ? (int)(e - p) : (int)strlen(p);
        char seg[96];
        snprintf(seg, sizeof(seg), "%.*s", len < 95 ? len : 95, p);
        char *c = strchr(seg, ':');
        if (c) {
            *c = 0;
            const char *lab = c + 1;
            while (*lab == ' ') lab++;
            int kw = (int)strlen(seg) * 16 + 14;
            fill(x, y - 4, kw, 40, C_ACCENT);
            text(x + 7, y, seg, 2, C_BG);
            x += kw + 8;
            text(x, y, lab, 2, C_TEXT);
            x += (int)strlen(lab) * 16;
        } else {
            text(x, y, seg, 2, C_DIM);
            x += (int)strlen(seg) * 16;
        }
        x += 22;
        if (!e) break;
        p = e + 3;
    }
}

#define ROW_H 46
#define LIST_Y 190
#define LIST_ROWS 15

static bool g_updCheck = false;  // true mientras se busca una version nueva de la app
static int g_busyKind = 0;        // tipo del trabajo de red en curso (4 = detalle: no tapa la pantalla)

#define GRID_COLS 1
#define GRID_ROWS 4
#define CARD_W 632
#define CARD_H 84
#define CARD_GAP 8
#define GRID_X0 1244
#define GRID_Y 198

static const char *SORT_KEY[5] = {"popular", "downloads", "updated", "new", "name"};
static const char *SORT_LABEL[5] = {"Popular", "Mas bajado", "Actualizado", "Nuevo", "Nombre"};

static void fmt_count(long n, char *out, size_t cap) {
    if (n < 1000) snprintf(out, cap, "%ld", n);
    else if (n < 1000000) snprintf(out, cap, "%.1fK", n / 1000.0);
    else snprintf(out, cap, "%.1fM", n / 1000000.0);
}

static bool quiet_job() { return g_busyKind == 4 || g_busyKind == 5 || (g_busyKind == 3 && g_updSilent) || (g_busyKind == 1 && g_catSilent); }

static int g_dlPhase = 0;  // 1 = comprobando el archivo bajado (SHA-1)
static void draw_busy() {
    if (quiet_job()) return;
    if (A.busy) {
        int w = 1300, h = 240, x = (SCREEN_W - w) / 2, y = (SCREEN_H - h) / 2;
        fill(x - 4, y - 4, w + 8, h + 8, C_ACCENT);
        fill(x, y, w, h, C_PANEL);
        unsigned long secs = (unsigned long)((plat_ms() - A.jobStart) / 1000);
        char s[160];
        if (A.dlName[0]) {
            text(x + 40, y + 30, g_dlPhase == 1 ? "Comprobando que el archivo no este danado..." : "Descargando", 2, C_ACCENT);
            text(x + 40, y + 70, A.dlName, 2, C_TEXT, 70);
            int bx = x + 40, by = y + 120, bw = w - 80, bh = 30;
            fill(bx, by, bw, bh, C_BG);
            if (A.dlTotal > 0) fill(bx, by, (int)((long long)bw * A.dlDone / A.dlTotal), bh, g_dlPhase == 1 ? C_ACCENT : C_OK);
            char a1[24], b1[24];
            fmt_size(A.dlDone, a1, sizeof(a1));
            fmt_size(A.dlTotal, b1, sizeof(b1));
            // velocidad (media de los ultimos segundos) y tiempo restante
            static uint64_t sT = 0;
            static long sD = 0;
            static double sSpeed = 0;
            uint64_t now = plat_ms();
            if (sT == 0 || A.dlDone < sD || now - sT > 5000 || secs == 0) { sT = now; sD = A.dlDone; sSpeed = 0; }
            else if (now - sT >= 1000) {
                double inst = (double)(A.dlDone - sD) * 1000.0 / (double)(now - sT);
                sSpeed = sSpeed > 0 ? sSpeed * 0.7 + inst * 0.3 : inst;
                sT = now;
                sD = A.dlDone;
            }
            char sp[48] = "", eta[48] = "";
            if (g_dlPhase == 0 && sSpeed > 1024) {
                snprintf(sp, sizeof(sp), "   %.1f MB/s", sSpeed / 1048576.0);
                if (A.dlTotal > A.dlDone) {
                    unsigned long left = (unsigned long)((double)(A.dlTotal - A.dlDone) / sSpeed);
                    if (left >= 3600) snprintf(eta, sizeof(eta), "   quedan %luh %02lum", left / 3600, (left % 3600) / 60);
                    else snprintf(eta, sizeof(eta), "   quedan %lum %02lus", left / 60, left % 60);
                }
            }
            snprintf(s, sizeof(s), "%s / %s   %lus%s%s   (Circulo: %s)", a1, b1, secs, sp, eta, g_dlPhase == 1 ? "cancelar" : "pausar");
            text(bx, by + 50, s, 2, C_DIM);
        } else {
            if (A.mode == M_GITHUB) {
                text(x + 40, y + 30, g_updCheck ? "Buscando actualizacion de McPatch..." : "Cargando catalogo...", 2, C_ACCENT);
                snprintf(s, sizeof(s), "Conectando con GitHub   %lus", secs);
            } else {
                text(x + 40, y + 30, "Buscando...", 2, C_ACCENT);
                snprintf(s, sizeof(s), "Conectando con %d.%d.%d.%d:%d   %lus", A.srv.ip[0], A.srv.ip[1], A.srv.ip[2], A.srv.ip[3], A.srv.port, secs);
            }
            text(x + 40, y + 80, s, 2, C_TEXT);
            text(x + 40, y + 130, "Circulo: cancelar", 2, C_DIM);
            if (secs >= 6)
                text(x + 40, y + 175, A.mode == M_GITHUB ? "Tarda mucho: revisa tu conexion a internet." : "Tarda mucho: revisa la IP (cancela y pulsa Triangulo).", 2, C_ERR, 70);
        }
    }
}

static void draw_heart(int x, int y, int sc, uint32_t c) {
    static const unsigned char H[8] = {0x66, 0xFF, 0xFF, 0xFF, 0x7E, 0x3C, 0x18, 0x00};
    for (int r = 0; r < 8; r++)
        for (int b = 0; b < 8; b++)
            if (H[r] & (0x80 >> b)) fill(x + b * sc, y + r * sc, sc, sc, c);
}

// ---- Minecraft instalado: lee la version en <appmeta>/<CUSA>/param.sfo ----
struct McInst { const char *tid; int reg; bool found; char ver[16]; int num; };
static McInst g_inst[3] = {{"CUSA00744", 1, false, "", 0}, {"CUSA00265", 2, false, "", 0}, {"CUSA00283", 3, false, "", 0}};

static int ver_num(const char *v) {  // "03.54" / "3.54" -> 354
    int a = 0, b = 0;
    int k = sscanf(v ? v : "", "%d.%d", &a, &b);
    return k >= 1 ? a * 100 + (k >= 2 ? b : 0) : 0;
}

static unsigned rd_u32(const unsigned char *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned)p[3] << 24); }

// Busca una clave de texto en un param.sfo (formato PSF). Devuelve true si la encontro.
static bool sfo_get(const char *path, const char *key, char *out, size_t cap) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    static unsigned char buf[65536];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (n < 20 || memcmp(buf, "\0PSF", 4) != 0) return false;
    unsigned kt = rd_u32(buf + 8), dt = rd_u32(buf + 12), cnt = rd_u32(buf + 16);
    if (cnt > 200) cnt = 200;
    for (unsigned i = 0; i < cnt; i++) {
        size_t e = 20 + (size_t)i * 16;
        if (e + 16 > n) break;
        unsigned ko = buf[e] | (buf[e + 1] << 8), dlen = rd_u32(buf + e + 4), doff = rd_u32(buf + e + 12);
        if (kt + ko >= n || dt + doff >= n) continue;
        if (strcmp((const char *)buf + kt + ko, key) != 0) continue;
        size_t m = dlen < cap - 1 ? dlen : cap - 1;
        if (dt + doff + m > n) m = n - dt - doff;
        memcpy(out, buf + dt + doff, m);
        out[m] = 0;
        return true;
    }
    return false;
}

static void detect_installed() {
    for (int i = 0; i < 3; i++) {
        char p[200], v[32] = "";
        snprintf(p, sizeof(p), "%s/%s/param.sfo", plat_appmeta_dir(), g_inst[i].tid);
        g_inst[i].found = sfo_get(p, "APP_VER", v, sizeof(v)) || sfo_get(p, "VERSION", v, sizeof(v));
        snprintf(g_inst[i].ver, sizeof(g_inst[i].ver), "%s", g_inst[i].found ? v : "");
        g_inst[i].num = g_inst[i].found ? ver_num(v) : 0;
    }
}

static int inst_for_item(const Item &it) {  // indice de g_inst del juego al que pertenece el parche, o -1
    for (int i = 0; i < 3; i++) if (!strncmp(it.id, g_inst[i].tid, 9)) return i;
    return -1;
}
static int inst_first_found() {
    for (int i = 0; i < 3; i++) if (g_inst[i].found) return i;
    return -1;
}
// 0 = sin datos, 1 = ya lo tienes (instalado >= parche), 2 = te falta (parche mas nuevo que lo instalado)
static int item_state(const Item &it) {
    int k = inst_for_item(it);
    if (k < 0 || !g_inst[k].found) return 0;
    return g_inst[k].num >= ver_num(it.ver) ? 1 : 2;
}

// ---- Diseno propio de McPatch: minimalista, blanco con azul cielo (paleta fija, no usa los temas) ----
struct Theme { const char *name; uint32_t bg, bg2, line, blue, blue_l, blue_b, text, dim, ok, ok_l, bad, bad_l; };
static const Theme THS[5] = {
    {"Flores", RGB(16, 16, 20), RGB(34, 34, 40), RGB(56, 56, 66), RGB(112, 122, 168), RGB(46, 46, 58), RGB(84, 88, 112), RGB(240, 240, 246), RGB(152, 152, 164), RGB(110, 210, 160), RGB(36, 60, 52), RGB(240, 100, 110), RGB(70, 32, 40)},
    {"Cielo", RGB(255, 255, 255), RGB(236, 246, 255), RGB(228, 233, 240), RGB(104, 178, 240), RGB(222, 238, 252), RGB(196, 222, 246), RGB(48, 54, 66), RGB(146, 154, 168), RGB(84, 190, 140), RGB(222, 245, 235), RGB(232, 110, 100), RGB(253, 232, 229)},
    {"Verde", RGB(12, 26, 16), RGB(22, 48, 28), RGB(36, 64, 42), RGB(92, 204, 84), RGB(30, 60, 36), RGB(50, 98, 56), RGB(228, 246, 226), RGB(130, 170, 128), RGB(92, 204, 84), RGB(28, 66, 40), RGB(236, 100, 90), RGB(76, 32, 30)},
    {"Rojo", RGB(28, 10, 14), RGB(60, 18, 26), RGB(72, 30, 38), RGB(214, 58, 72), RGB(62, 24, 30), RGB(110, 44, 54), RGB(252, 236, 236), RGB(190, 142, 148), RGB(96, 200, 150), RGB(34, 64, 50), RGB(255, 160, 60), RGB(80, 50, 20)},
    {"Manga", RGB(250, 250, 252), RGB(232, 232, 238), RGB(212, 212, 220), RGB(74, 80, 104), RGB(226, 228, 238), RGB(186, 190, 206), RGB(34, 36, 44), RGB(120, 124, 136), RGB(60, 170, 120), RGB(220, 244, 232), RGB(224, 86, 86), RGB(252, 228, 228)},
};
static int g_style = 0;
#define P_BG THS[g_style].bg
#define P_LINE THS[g_style].line
#define P_BLUE THS[g_style].blue
#define P_BLUE_L THS[g_style].blue_l
#define P_BLUE_B THS[g_style].blue_b
#define P_TEXT THS[g_style].text
#define P_OK THS[g_style].ok
#define P_OK_L THS[g_style].ok_l
#define P_BAD THS[g_style].bad
#define P_BAD_L THS[g_style].bad_l
#define P_ON RGB(255, 255, 255)

// Sistema PS4 del usuario (0 = sin elegir). Se elige con R2 y se guarda en prefs.txt. Valor: 1352 = 13.52
static int g_myfw = 0;
static const int FW_LIST[] = {0, 505, 672, 702, 755, 900, 1100, 1150, 1200, 1250, 1300, 1304, 1350, 1352, 1400, 1404};
static int fw_num(const char *s) {
    int a = 0, b = 0;
    return sscanf(s, "%d.%d", &a, &b) == 2 ? a * 100 + b : 0;
}
static void fw_cycle() {
    int n = (int)(sizeof(FW_LIST) / sizeof(FW_LIST[0])), k = 0;
    for (int i = 0; i < n; i++) if (FW_LIST[i] == g_myfw) k = i;
    g_myfw = FW_LIST[(k + 1) % n];
}
static void prefs_save();
#define P_DIM THS[g_style].dim

static int g_reg = 0;  // 0 = todas, 1 = America, 2 = Europa/Asia, 3 = Japon
static const char *REG_Q[4] = {"", "America", "Europa", "Japon"};
static const char *REG_LABEL[4] = {"Todas", "America", "Europa/Asia", "Japon"};
static int reg_count(int r) {
    int n = 0;
    for (int i = 0; A.cat && i < A.catN; i++) if (!r || strstr(A.cat[i].name, REG_Q[r])) n++;
    return n;
}

// Rectangulo con esquinas redondeadas (relleno).
static void rrect(int x, int y, int w, int h, int r, uint32_t c) {
    if (r * 2 > h) r = h / 2;
    for (int dy = 0; dy < h; dy++) {
        int inset = 0;
        if (dy < r) { int d = r - dy; inset = r - isqrt_i(r * r - d * d + 1); }
        else if (dy >= h - r) { int d = dy - (h - r - 1); inset = r - isqrt_i(r * r - d * d + 1); }
        fill(x + inset, y + dy, w - inset * 2, 1, c);
    }
}
// Rectangulo redondeado con borde de grosor t.
static void rframe(int x, int y, int w, int h, int r, int t, uint32_t border, uint32_t inner) {
    rrect(x, y, w, h, r, border);
    rrect(x + t, y + t, w - t * 2, h - t * 2, r > t ? r - t : 1, inner);
}

// Fila de la coleccion (estilo panel): mosaico con la version | nombre, datos y barra | sistema que pide.
static uint32_t reg_color(const char *author) {
    if (strstr(author, "America")) return P_BLUE;
    if (strstr(author, "Europa")) return P_OK;
    return RGB(255, 150, 60);
}
static void draw_card(int idx, int x, int y, bool sel) {
    const Item &it = A.items[idx];
    int need = it.fw[0] ? fw_num(it.fw) : 0;
    bool bad = g_myfw > 0 && need > g_myfw;
    if (sel) rframe(x, y, CARD_W, CARD_H, 18, 3, bad ? P_BAD : P_BLUE, mix(P_BG, bad ? P_BAD_L : P_BLUE_L, 85));
    else rframe(x, y, CARD_W, CARD_H, 18, 2, P_LINE, mix(P_BG, P_BLUE_L, 15));
    uint32_t rc = reg_color(it.author);
    rrect(x + 10, y + 8, 124, 68, 14, bad ? mix(P_BG, P_DIM, 70) : mix(P_BG, rc, 75));
    char vb[16];
    snprintf(vb, sizeof(vb), "%.8s", it.ver[0] ? it.ver : "?");
    text(x + 10 + (124 - text_w(vb, 3)) / 2, y + 22, vb, 3, P_ON);
    int tx = x + 152;
    char l1[64], l2[64], sz[24];
    fmt_size(it.size, sz, sizeof(sz));
    snprintf(l1, sizeof(l1), "%s  %.9s", it.author[0] ? it.author : "Minecraft", it.id);
    if (it.mc[0]) snprintf(l2, sizeof(l2), "MC %s   %s", it.mc, sz);
    else snprintf(l2, sizeof(l2), "%s", sz);
    text(tx, y + 6, l1, 2, P_TEXT, 20);
    text(tx, y + 32, l2, 2, P_DIM, 24);
    int st = item_state(it);
    char pp[300];
    snprintf(pp, sizeof(pp), "/data/pkg/%s", it.file);
    bool d = false;
    long fsz = 0;
    bool have = it.file[0] && plat_stat(pp, &d, &fsz) && !d;
    int full = (st == 1 || have) ? 100 : 0;
    rrect(tx, y + 66, 300, 8, 4, P_LINE);
    if (full) rrect(tx, y + 66, 300 * full / 100, 8, 4, st == 1 ? P_OK : P_BLUE);
    if (it.fw[0]) {
        char fwb[16];
        snprintf(fwb, sizeof(fwb), "%s", it.fw);
        int fw_ = text_w(fwb, 2) + 24;
        uint32_t cbg = g_myfw > 0 ? (bad ? P_BAD : P_OK) : P_BLUE_B;
        rrect(x + CARD_W - 14 - fw_, y + 8, fw_, 32, 16, cbg);
        text(x + CARD_W - 14 - fw_ + 12, y + 12, fwb, 2, g_myfw > 0 ? P_ON : P_TEXT);
    }
    const char *bt = NULL;
    uint32_t bb = P_BLUE_B, bf = P_TEXT;
    if (it.flag == 1) { bt = "NUEVO"; bb = RGB(255, 150, 60); bf = P_ON; }
    else if (st == 1) { bt = "INSTALADO"; bb = P_OK; bf = P_ON; }
    else if (st == 2) { bt = "PARA TI"; bb = P_BLUE; bf = P_ON; }
    else if (have) bt = "BAJADO";
    if (bt) {
        int bw = text_w(bt, 2) + 24;
        rrect(x + CARD_W - 14 - bw, y + 46, bw, 32, 16, bb);
        text(x + CARD_W - 14 - bw + 12, y + 50, bt, 2, bf);
    }
}

// Pantalla de detalle: foto grande, datos y descripcion con scroll.
static void draw_detail() {
    draw_header("McPatch - Detalle");
    bool shots = A.mode == M_GITHUB && g_det.img[0] && g_det.nshots > 0;
    int ix = 50, iy = 120, isz = shots ? 256 : 384;
    fill(ix - 4, iy - 4, isz + 8, isz + 8, C_ACCENT);
    draw_thumb(ix, iy, isz, g_det, THUMB_BIG);
    for (int k = 0; shots && k < g_det.nshots; k++) {  // capturas de pantalla: thumbs/shots/<img>_<n>
        int sy = iy + isz + 20 + k * 156;
        char key[24];
        snprintf(key, sizeof(key), "%s_%d", g_det.img, k + 1);
        fill(ix - 3, sy - 3, 262, 150, C_BAR);
        fill(ix, sy, 256, 144, C_BG);
        bool got = false;
        {
            std::lock_guard<std::mutex> lk(g_thMx);
            Thumb *t = th_find(key, THUMB_LIST);
            if (t && t->px) { t->stamp = ++g_thStamp; blit_rect(ix, sy, 256, 144, t->px, t->w, t->h); got = true; }
        }
        if (!got) {
            text(ix + 96, sy + 64, "...", 2, C_DIM);
            bool asked;
            { std::lock_guard<std::mutex> lk(g_thMx); asked = th_find(key, THUMB_LIST) != NULL; }
            if (!asked) {
                char rel[64], url[420];
                snprintf(rel, sizeof(rel), "shots/%s.t96", key);
                resolve_url(A.catalogUrl, rel, url, sizeof(url));
                th_request(key, THUMB_LIST, url);
            }
        }
    }
    int tx = ix + isz + 50;
    text(tx, 120, g_det.name, 3, C_TEXT, (SCREEN_W - tx - 40) / 24);
    char s[160], a1[24], b1[24];
    s[0] = 0;
    if (g_det.author[0]) snprintf(s, sizeof(s), "por %s     ", g_det.author);
    if (g_dVer[0]) snprintf(s + strlen(s), sizeof(s) - strlen(s), "Minecraft: %s", g_dVer);
    if (s[0]) text(tx, 176, s, 2, C_ACCENT, 80);
    fmt_count(g_det.dl, a1, sizeof(a1));
    fmt_size(g_det.size, b1, sizeof(b1));
    snprintf(s, sizeof(s), "Descargas: %s    Actualizado: %s    Tamano: %s", a1, g_det.upd[0] ? g_det.upd : "?", b1);
    text(tx, 214, s, 2, C_DIM, 80);
    snprintf(s, sizeof(s), "Archivo: %s", g_det.file);
    text(tx, 248, s, 2, C_DIM, 80);
    if (g_det.fav) { draw_heart(SCREEN_W - 90, 118, 4, C_ACC2); }
    if (g_det.flag == 3) text(tx, 282, "Ya descargado (al dia)", 2, C_DIM);
    else if (g_det.flag == 2) text(tx, 282, A.mode == M_LAN ? "Hay una version mas nueva: pulsa X para actualizar" : "Actualizado en el catalogo: pulsa X para bajarlo", 2, C_ACCENT, 80);
    else if (g_det.flag == 1) text(tx, 282, "Nuevo en el catalogo", 2, C_OK);
    fill(tx, 322, SCREEN_W - tx - 40, 2, C_BAR);
    int y0 = 336, lh = 34, vis = 17;
    if (A.busy && g_busyKind == 4) text(tx, y0, "Cargando descripcion...", 2, C_DIM);
    for (int i = 0; i < vis && g_dTop + i < g_dN; i++) text(tx, y0 + i * lh, g_dl[g_dTop + i], 2, C_TEXT, DCOLS + 2);
    if (g_dN > vis) {
        int h = vis * lh, bh = h * vis / g_dN;
        if (bh < 30) bh = 30;
        int by = y0 + (h - bh) * g_dTop / (g_dN - vis);
        fill(SCREEN_W - 22, y0, 8, h, C_PANEL);
        fill(SCREEN_W - 22, by, 8, bh, C_ACCENT);
    }
    draw_busy();
    draw_footer(g_det.flag == 2 ? "X: actualizar | Tri: bajar e instalar | Cuad: favorito | Arr/Abj: leer | R2: instalar | Circ: volver" : "X: descargar | Tri: bajar e instalar | Cuad: favorito | Arr/Abj: leer | R2: instalar | Circ: volver");
}

static void draw_pill(int x, int y, int w, const char *lab) {
    rrect(x, y, w, 48, 24, P_BLUE);
    text(x + (w - text_w(lab, 2)) / 2, y + 7, lab, 2, P_ON);
}

// ---- Fondos de pantalla (se cambian con Triangulo) ----
static unsigned hsh(unsigned i) { i = (i + 0x9e3779b9u) * 2654435761u; i ^= i >> 15; i *= 2246822519u; i ^= i >> 13; return i; }
// ---- utilidades de dibujo con transparencia ----
static void fill_a(int x, int y, int w, int h, uint32_t col, int a) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > SCREEN_W) w = SCREEN_W - x;
    if (y + h > SCREEN_H) h = SCREEN_H - y;
    if (w <= 0 || h <= 0 || a <= 0) return;
    if (a > 255) a = 255;
    int cr = (col >> 16) & 255, cg = (col >> 8) & 255, cb = col & 255, ia = 256 - a;
    for (int yy = y; yy < y + h; yy++) {
        uint32_t *p = FB + (size_t)yy * SCREEN_W + x;
        for (int xx = 0; xx < w; xx++) {
            uint32_t d = p[xx];
            int r = (((d >> 16) & 255) * ia + cr * a) >> 8, g = (((d >> 8) & 255) * ia + cg * a) >> 8, b = ((d & 255) * ia + cb * a) >> 8;
            p[xx] = 0x80000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        }
    }
}
static int isq(int v) { if (v <= 0) return 0; int x = v, y = (x + 1) / 2; while (y < x) { x = y; y = (x + v / x) / 2; } return x; }
static void circ_a(int cx, int cy, int r, uint32_t col, int a) {
    for (int dy = -r; dy <= r; dy++) { int dx = isq(r * r - dy * dy); fill_a(cx - dx, cy + dy, dx * 2 + 1, 1, col, a); }
}
static void glow(int cx, int cy, int r, uint32_t col, int strength) {
    for (int i = 0; i < 14; i++) circ_a(cx, cy, r * (14 - i) / 14, col, strength / 14 + 1);
}
static int tri(int x, int p) { x %= p; if (x < 0) x += p; return x < p / 2 ? x : p - x; }
// Silueta de montanas/colinas: altura base + dos ondas triangulares
static void ridge(int base, int p1, int a1, int o1, int p2, int a2, int o2, uint32_t col, int step) {
    for (int x = 0; x < SCREEN_W; x += step) {
        int h = base + tri(x + o1, p1) * a1 / (p1 / 2) + tri(x + o2, p2) * a2 / (p2 / 2);
        fill_a(x, SCREEN_H - h, step, h, col, 255);
    }
}
static void vgrad3(uint32_t top, uint32_t mid, uint32_t bot, int ymid) {
    fill_vgrad(0, 0, SCREEN_W, ymid, top, mid);
    fill_vgrad(0, ymid, SCREEN_W, SCREEN_H - ymid, mid, bot);
}
static void cloud(int x, int y, int s, uint32_t col, int a) {
    circ_a(x, y, s, col, a); circ_a(x + s, y - s / 3, s * 14 / 10, col, a); circ_a(x + s * 22 / 10, y, s * 12 / 10, col, a);
    circ_a(x + s * 33 / 10, y + s / 5, s, col, a);
    circ_a(x + s * 16 / 10, y + s / 3, s * 11 / 10, col, a);
}

// Escena fija de cada fondo (se dibuja una sola vez y se guarda en memoria)
static void wall_static(int s) {
    if (s == 0) {  // Cielo: dia soleado con nubes y colinas
        fill_vgrad(0, 0, SCREEN_W, SCREEN_H, RGB(112, 186, 252), RGB(226, 242, 255));
        glow(1620, 170, 360, RGB(255, 250, 214), 150);
        circ_a(1620, 170, 70, RGB(255, 252, 232), 255);
        cloud(120, 330, 46, RGB(255, 255, 255), 200);
        cloud(900, 220, 38, RGB(255, 255, 255), 170);
        cloud(1300, 620, 50, RGB(255, 255, 255), 150);
        ridge(190, 900, 90, 0, 420, 40, 130, RGB(170, 220, 214), 2);
        ridge(120, 760, 70, 200, 300, 30, 40, RGB(140, 206, 190), 2);
        ridge(60, 640, 50, 90, 240, 20, 10, RGB(108, 186, 160), 2);
    } else if (s == 1) {  // Noche: luna, estrellas, montanas y ciudad
        fill_vgrad(0, 0, SCREEN_W, SCREEN_H, RGB(8, 5, 28), RGB(74, 32, 124));
        for (int i = 0; i < 150; i++) {
            int x = (int)(hsh(i) % SCREEN_W), y = (int)(hsh(i + 400) % 700), sz = 1 + (int)(hsh(i + 800) % 3);
            fill_a(x, y, sz, sz, RGB(235, 228, 255), 90 + (int)(hsh(i + 1200) % 150));
        }
        glow(1650, 210, 340, RGB(170, 140, 255), 110);
        circ_a(1650, 210, 92, RGB(250, 244, 226), 255);
        circ_a(1624, 190, 16, RGB(226, 218, 200), 200);
        circ_a(1676, 236, 22, RGB(226, 218, 200), 190);
        circ_a(1668, 172, 10, RGB(226, 218, 200), 180);
        ridge(260, 1100, 130, 100, 380, 50, 20, RGB(48, 22, 92), 2);
        ridge(150, 800, 80, 300, 260, 30, 90, RGB(32, 14, 70), 2);
        for (int i = 0; i < 34; i++) {
            int bw = 46 + (int)(hsh(i + 50) % 50), bx = i * 58 - 20, bh = 80 + (int)(hsh(i + 90) % 250);
            fill_a(bx, SCREEN_H - bh, bw, bh, RGB(16, 9, 38), 255);
            for (int wy = SCREEN_H - bh + 14; wy < SCREEN_H - 20; wy += 26)
                for (int wx = bx + 8; wx < bx + bw - 12; wx += 18)
                    if (hsh(wx * 7 + wy) % 3 == 0) fill_a(wx, wy, 8, 12, (hsh(wx + wy) & 1) ? RGB(255, 214, 120) : RGB(200, 150, 255), 220);
        }
    } else if (s == 2) {  // Bosque: terreno de bloques, luna cuadrada y pinos
        fill_vgrad(0, 0, SCREEN_W, SCREEN_H, RGB(4, 18, 20), RGB(22, 74, 46));
        for (int i = 0; i < 90; i++) fill_a((int)(hsh(i) % SCREEN_W), (int)(hsh(i + 300) % 520), 3, 3, RGB(214, 255, 220), 80 + (int)(hsh(i + 600) % 140));
        glow(1620, 170, 300, RGB(170, 255, 190), 90);
        fill_a(1570, 120, 100, 100, RGB(232, 252, 224), 255);
        fill_a(1590, 140, 24, 24, RGB(206, 232, 200), 255);
        for (int L = 0; L < 3; L++) {
            uint32_t cols[3] = {RGB(10, 46, 34), RGB(14, 64, 40), RGB(22, 90, 48)};
            for (int x = 0; x < SCREEN_W; x += 40) {
                int h = 170 + L * 90 + (tri(x + L * 220, 1200) * 160 / 600 / 40) * 40 + (tri(x * 3 + L * 90, 700) * 90 / 350 / 40) * 40 - 60;
                fill_a(x, SCREEN_H - h, 40, h, cols[L], 255);
                fill_a(x, SCREEN_H - h, 40, 8, L == 2 ? RGB(74, 164, 66) : mix(cols[L], RGB(74, 164, 66), 40), 255);
            }
        }
        for (int i = 0; i < 9; i++) {
            int tx = 80 + i * 220 + (int)(hsh(i) % 80), ty = SCREEN_H - 150 - (int)(hsh(i + 20) % 60);
            fill_a(tx - 8, ty - 70, 16, 80, RGB(70, 44, 26), 255);
            for (int k = 0; k < 4; k++) fill_a(tx - 70 + k * 16, ty - 130 - k * 40, 140 - k * 32, 40, RGB(18, 104 - k * 6, 52), 255);
        }
    } else if (s == 3) {  // Atardecer: sol grande, nubes y montanas
        vgrad3(RGB(40, 16, 84), RGB(214, 78, 112), RGB(255, 176, 100), 640);
        glow(960, 760, 560, RGB(255, 196, 120), 150);
        circ_a(960, 760, 190, RGB(255, 232, 170), 255);
        for (int k = 0; k < 6; k++) fill_a(740, 700 + k * 28, 440, 6 + k * 2, RGB(214, 78, 112), 170);
        ridge(230, 1000, 130, 40, 330, 50, 100, RGB(104, 34, 92), 2);
        ridge(130, 760, 90, 350, 260, 30, 30, RGB(70, 22, 72), 2);
        ridge(60, 560, 60, 120, 210, 20, 70, RGB(38, 12, 52), 2);
    } else {  // Oceano: bajo el agua, rayos de luz y fondo marino
        fill_vgrad(0, 0, SCREEN_W, SCREEN_H, RGB(6, 40, 92), RGB(4, 84, 122));
        for (int k = 0; k < 7; k++) {
            int x0 = 120 + k * 280;
            for (int y = 0; y < SCREEN_H; y += 2) fill_a(x0 + y * 3 / 10, y, 90 + k * 14, 2, RGB(160, 236, 255), 12 + (SCREEN_H - y) / 70);
        }
        glow(960, -60, 700, RGB(180, 240, 255), 90);
        ridge(120, 900, 70, 0, 340, 30, 60, RGB(34, 112, 120), 2);
        ridge(70, 640, 50, 230, 230, 20, 10, RGB(20, 86, 100), 2);
        for (int i = 0; i < 18; i++) {  // algas
            int bx = (int)(hsh(i) % SCREEN_W), bh = 90 + (int)(hsh(i + 9) % 140);
            for (int y = 0; y < bh; y += 6) fill_a(bx + tri(y * 2 + i * 37, 80) / 4, SCREEN_H - 40 - y, 10, 8, RGB(24, 150, 110), 230);
        }
    }
}

// Partes que se mueven en cada fondo
static void wall_anim(int s, unsigned ms) {
    if (s == 0) {
        for (int i = 0; i < 3; i++) {
            int x = (int)((ms / (26 + i * 12) + i * 700) % (SCREEN_W + 700)) - 400;
            cloud(x, 150 + i * 280, 34 + i * 6, RGB(255, 255, 255), 150);
        }
        for (int i = 0; i < 3; i++) {  // pajaros
            int x = (int)((ms / 14 + i * 300) % (SCREEN_W + 200)) - 100, y = 420 + i * 60 + tri((int)(ms / 6) + i * 80, 120) / 4;
            fill_a(x, y, 14, 3, RGB(60, 90, 130), 220); fill_a(x + 14, y - 3, 14, 3, RGB(60, 90, 130), 220);
        }
    } else if (s == 1) {
        for (int i = 0; i < 40; i++) {
            int x = (int)(hsh(i + 2000) % SCREEN_W), y = (int)(hsh(i + 2100) % 650), ph = (int)((ms / 5 + hsh(i + 2200) % 400) % 400);
            int lum = ph < 200 ? ph : 400 - ph;
            fill_a(x - 1, y - 1, 4, 4, RGB(255, 250, 255), 60 + lum);
        }
        int t = (int)(ms % 9000);
        if (t < 900) {  // estrella fugaz
            int px = 400 + t * 1, py = 80 + t / 2;
            for (int k = 0; k < 40; k++) fill_a(px - k * 6, py - k * 3, 5, 3, RGB(255, 255, 255), 230 - k * 5);
        }
    } else if (s == 2) {
        for (int i = 0; i < 34; i++) {
            int x = (int)(hsh(i + 30) % SCREEN_W) + tri((int)(ms / 9) + i * 70, 160) / 3, y = 380 + (int)(hsh(i + 60) % 560) + tri((int)(ms / 11) + i * 50, 120) / 3;
            int ph = (int)((ms / 6 + hsh(i) % 300) % 300), lum = ph < 150 ? ph : 300 - ph;
            fill_a(x - 4, y - 4, 14, 14, RGB(210, 255, 120), 20 + lum / 6);
            fill_a(x, y, 6, 6, RGB(236, 255, 160), 120 + lum);
        }
        for (int i = 0; i < 16; i++) {
            int x = (int)(hsh(i + 700) % (SCREEN_W / 8)) * 8, sp = 40 + (int)(hsh(i + 800) % 50);
            int y = (int)(((hsh(i + 900) % 2000) + ms / 4 * sp / 100) % (SCREEN_H + 60)) - 30;
            fill_a(x, y, 10, 10, RGB(96, 210, 90), 120);
        }
    } else if (s == 3) {
        for (int i = 0; i < 4; i++) {
            int w = 500 + i * 160, x = (int)((ms / (18 + i * 6) + i * 520) % (SCREEN_W + w)) - w, y = 120 + i * 120;
            fill_a(x, y, w, 10 + i * 3, RGB(255, 170, 150), 70 + i * 16);
            fill_a(x + w / 6, y + 14 + i * 3, w * 2 / 3, 6, RGB(255, 200, 160), 60);
        }
        for (int i = 0; i < 4; i++) {
            int x = (int)((ms / 12 + i * 260) % (SCREEN_W + 200)) - 100, y = 300 + i * 40 + tri((int)(ms / 5) + i * 60, 100) / 4;
            fill_a(x, y, 12, 3, RGB(50, 16, 60), 230); fill_a(x + 12, y - 3, 12, 3, RGB(50, 16, 60), 230);
        }
    } else {
        for (int i = 0; i < 26; i++) {
            int x = (int)(hsh(i + 40) % SCREEN_W) + tri((int)(ms / 8) + i * 90, 100) / 3, r = 5 + (int)(hsh(i + 80) % 9);
            int y = SCREEN_H + 20 - (int)(((hsh(i + 120) % 1500) + ms / 6 * (30 + hsh(i + 160) % 40) / 40) % (SCREEN_H + 60));
            circ_a(x, y, r, RGB(200, 244, 255), 50);
            circ_a(x - r / 3, y - r / 3, r / 4 + 1, RGB(255, 255, 255), 120);
        }
        for (int i = 0; i < 4; i++) {  // peces
            int dir = i & 1 ? -1 : 1, w = 90 + i * 12;
            int p = (int)((ms / (9 + i * 3) + i * 500) % (SCREEN_W + 300)) - 150, x = dir > 0 ? p : SCREEN_W - p, y = 330 + i * 140 + tri((int)(ms / 7) + i * 100, 120) / 4;
            uint32_t c = i & 1 ? RGB(255, 170, 90) : RGB(120, 220, 230);
            rrect(x, y, w, 34, 17, c);
            for (int k = 0; k < 18; k++) fill_a(dir > 0 ? x - k : x + w + k - 1, y + 17 - k, 2, 2 * k + 1, c, 255);
            fill_a(dir > 0 ? x + w - 24 : x + 16, y + 10, 6, 6, RGB(20, 30, 50), 255);
        }
    }
}

#ifndef WALL_DIR
#define WALL_DIR "/app0/Media/"
#endif
// Foto de fondo: archivo wallN.bin = 1280x720 RGB565 (se estira a 1920x1080 con suavizado).
static void dl_log(const char *fmt, ...);
static unsigned short g_wsrc[1280 * 720];
static char g_wallErr[96] = "";
static bool wall_photo(int s) {
    char p[160];
    snprintf(p, sizeof(p), WALL_DIR "wall%d.bin", s);
    FILE *f = fopen(p, "rb");
    if (!f) { snprintf(g_wallErr, sizeof(g_wallErr), "Fondo: no abre %s", p); return false; }
    const int W = 1280, H = 720;
    unsigned short *src = g_wsrc;
    size_t got = 0, want = (size_t)W * H * 2;
    while (got < want) {
        size_t r = fread((char *)src + got, 1, want - got > 65536 ? 65536 : want - got, f);
        if (r == 0) break;
        got += r;
    }
    fclose(f);
    if (got != want) { snprintf(g_wallErr, sizeof(g_wallErr), "Fondo: wall%d.bin leyo %ld de %ld", s, (long)got, (long)want); return false; }
    for (int y = 0; y < SCREEN_H; y++) {
        int fy = y * 2 * 256 / 3 - 85;  // (y+0.5)*2/3-0.5 en 8 bits
        if (fy < 0) fy = 0;
        int y0 = fy >> 8, wy = fy & 255;
        if (y0 > H - 2) { y0 = H - 2; wy = 255; }
        const unsigned short *r0 = src + (size_t)y0 * W, *r1 = r0 + W;
        uint32_t *dst = FB + (size_t)y * SCREEN_W;
        for (int x = 0; x < SCREEN_W; x++) {
            int fx = x * 2 * 256 / 3 - 85;
            if (fx < 0) fx = 0;
            int x0 = fx >> 8, wx = fx & 255;
            if (x0 > W - 2) { x0 = W - 2; wx = 255; }
            unsigned a = r0[x0], b = r0[x0 + 1], c = r1[x0], d = r1[x0 + 1];
            int rr = 0, gg = 0, bb = 0;
            unsigned q[4] = {a, b, c, d};
            int wgt[4] = {(256 - wx) * (256 - wy), wx * (256 - wy), (256 - wx) * wy, wx * wy};
            for (int k = 0; k < 4; k++) {
                rr += ((q[k] >> 11) & 31) * wgt[k];
                gg += ((q[k] >> 5) & 63) * wgt[k];
                bb += (q[k] & 31) * wgt[k];
            }
            rr >>= 16; gg >>= 16; bb >>= 16;
            dst[x] = RGB((rr << 3) | (rr >> 2), (gg << 2) | (gg >> 4), (bb << 3) | (bb >> 2));
        }
    }
    // oscurece o aclara un poco para que las letras se lean sobre la foto
    static const uint32_t TINT[5] = {RGB(0, 0, 0), RGB(255, 255, 255), RGB(0, 0, 0), RGB(0, 0, 0), RGB(255, 255, 255)};
    static const int TA[5] = {70, 35, 95, 105, 30};
    fill_a(0, 0, SCREEN_W, SCREEN_H, TINT[s], TA[s]);
    return true;
}

static uint32_t g_wcBuf[(size_t)SCREEN_W * SCREEN_H];
static uint32_t *g_wc = g_wcBuf;
static int g_ws = -1;
static bool g_wimg = false;
static void draw_wall() {
    static const int SCN[5] = {1, 0, 2, 3, 4};  // escena dibujada si falta la foto
    size_t n = (size_t)SCREEN_W * SCREEN_H;
    if (g_wc && g_ws == g_style) memcpy(FB, g_wc, n * 4);
    else {
        g_wimg = wall_photo(g_style);
        if (!g_wimg) { wall_static(SCN[g_style]); if (g_wallErr[0]) { set_status(P_BAD, "%s", g_wallErr); dl_log("%s", g_wallErr); } }
        if (g_wc) { memcpy(g_wc, FB, n * 4); g_ws = g_style; }
    }
    if (!g_wimg) wall_anim(SCN[g_style], (unsigned)plat_ms());
}

static void draw_ring(int cx, int cy, int r, int th, int pct, uint32_t track, uint32_t col) {
    double c = 0.99996192, s = 0.00872654, x = 0, y = -(double)r;  // 720 pasos, empieza arriba
    int lim = pct * 720 / 100;
    for (int i = 0; i < 720; i++) {
        rrect(cx + (int)x - th / 2, cy + (int)y - th / 2, th, th, th / 2, i < lim ? col : track);
        double nx = x * c - y * s, ny = x * s + y * c;
        x = nx; y = ny;
    }
}

// Reporte para mandarme por FTP: /data/mcpatch_reporte.txt (datos + final del registro de descargas)
static long file_size2(const char *path, long *viaStat, long *viaSeek);
static void save_report() {
    FILE *f = fopen("/data/mcpatch_reporte.txt", "w");
    if (!f) { set_status(P_BAD, "No pude crear /data/mcpatch_reporte.txt"); return; }
    fprintf(f, "McPatch v%s - REPORTE\n", APP_VERSION);
    fprintf(f, "Mi PS4: %d.%02d | region: %s | fondo: %s\n", g_myfw / 100, g_myfw % 100, REG_LABEL[g_reg], THS[g_style].name);
    fprintf(f, "Catalogo: %d parches | lista: %d\n", A.catN, A.n);
    for (int k = 0; k < 3; k++)
        fprintf(f, "Minecraft %s: %s v%d.%02d\n", g_inst[k].tid, g_inst[k].found ? "instalado" : "no detectado", g_inst[k].num / 100, g_inst[k].num % 100);
    if (A.n > 0 && A.sel < A.n) {
        const Item &it = A.items[A.sel];
        fprintf(f, "Seleccionado: %s | %s | ver %s | mc %s | pide PS4 %s | tam %ld\n", it.id, it.file, it.ver, it.mc, it.fw, it.size);
        char pp[300];
        snprintf(pp, sizeof(pp), "/data/pkg/%s", it.file);
        long sz = file_size2(pp, NULL, NULL);
        fprintf(f, "Archivo bajado: %ld bytes (esperado %ld)\n", sz, it.size);
    }
    fprintf(f, "Estado: %s\n\n--- registro de descargas (final) ---\n", A.status);
    FILE *lg = fopen("/data/mcpatch_log.txt", "r");
    if (lg) {
        fseek(lg, 0, SEEK_END);
        long n = ftell(lg), from = n > 4000 ? n - 4000 : 0;
        fseek(lg, from, SEEK_SET);
        char buf[512];
        size_t r;
        while ((r = fread(buf, 1, sizeof(buf), lg)) > 0) fwrite(buf, 1, r, f);
        fclose(lg);
    } else fprintf(f, "(sin registro todavia)\n");
    fclose(f);
    set_status(P_OK, "Reporte guardado: /data/mcpatch_reporte.txt (mandamelo por FTP)");
}

static uint32_t pnl() { return mix(P_BG, P_BLUE_L, 35); }
// Rectangulo redondeado con degradado vertical (arriba -> abajo)
static void rgrad(int x, int y, int w, int h, int r, uint32_t top, uint32_t bot, int a = 255) {
    if (r * 2 > h) r = h / 2;
    for (int dy = 0; dy < h; dy++) {
        int inset = 0;
        if (dy < r) { int d = r - dy; inset = r - isq(r * r - d * d + 1); }
        else if (dy >= h - r) { int d = dy - (h - r - 1); inset = r - isq(r * r - d * d + 1); }
        fill_a(x + inset, y + dy, w - inset * 2, 1, mix(top, bot, h > 1 ? dy * 100 / (h - 1) : 0), a);
    }
}
// Solo el borde (anillo) de un rectangulo redondeado, grosor t
static void rring(int x, int y, int w, int h, int r, int t, uint32_t col) {
    for (int dy = 0; dy < h; dy++) {
        int io = 0, ii = 0;
        if (dy < r) { int d = r - dy; io = r - isq(r * r - d * d + 1); }
        else if (dy >= h - r) { int d = dy - (h - r - 1); io = r - isq(r * r - d * d + 1); }
        int dy2 = dy < t ? t - dy : (dy >= h - t ? dy - (h - t - 1) : 0);
        if (dy < t || dy >= h - t) { fill(x + io, y + dy, w - io * 2, 1, col); continue; }
        int ri = r - t; int yy = dy;
        if (yy < r) { int d = r - yy; ii = r - isq(ri * ri - d * d + 1 > 0 ? ri * ri - d * d + 1 : 0) ; if (d > ri) ii = r; }
        else if (yy >= h - r) { int d = yy - (h - r - 1); ii = r - isq(ri * ri - d * d + 1 > 0 ? ri * ri - d * d + 1 : 0); if (d > ri) ii = r; }
        else ii = t;
        if (ii < io + 1) ii = io + 1;
        if (ii > io + t + 4 && !(yy < r || yy >= h - r)) ii = io + t;
        int wl = ii - io; if (wl > 0) { fill(x + io, y + dy, wl, 1, col); fill(x + w - ii, y + dy, wl, 1, col); }
        (void)dy2;
    }
}
static void panel(int x, int y, int w, int h, const char *title) {
    rgrad(x + 2, y + 2, w - 4, h - 4, 20, mix(pnl(), P_BLUE, 14), mix(pnl(), P_BG, 45), 130);
    rring(x, y, w, h, 22, 2, mix(P_BLUE, P_LINE, 70));
    fill(x + 24, y + 2, w - 48, 1, mix(P_BLUE, P_TEXT, 30));
    if (title) text(x + 22, y + 14, title, 2, P_TEXT);
}

static void draw_list() {
    draw_wall();
#ifdef WALL_ONLY
    return;
#endif
    int good = 0, tot = A.catN, nuevos = 0;
    char newest[12] = "";
    for (int i = 0; A.cat && i < A.catN; i++) {
        int nf = A.cat[i].fw[0] ? fw_num(A.cat[i].fw) : 0;
        if (g_myfw > 0 && nf <= g_myfw) good++;
        if (A.cat[i].flag == 1) nuevos++;
        if (strcmp(A.cat[i].upd, newest) > 0) snprintf(newest, sizeof(newest), "%s", A.cat[i].upd);
    }
    int pct = (g_myfw > 0 && tot > 0) ? good * 100 / tot : 0;
    const Item *cur = (A.n > 0 && A.sel < A.n) ? &A.items[A.sel] : NULL;
    bool curBad = cur && g_myfw > 0 && cur->fw[0] && fw_num(cur->fw) > g_myfw;

    // ---- barra lateral ----
    fill_a(0, 0, 280, SCREEN_H, mix(P_BG, P_BLUE_L, 20), 190);
    fill(280, 0, 2, SCREEN_H, P_LINE);
    rrect(22, 22, 64, 64, 18, P_BLUE);
    text(22 + (64 - text_w("M", 5)) / 2, 30, "M", 5, P_ON);
    text(100, 28, "McPatch", 3, P_TEXT);
    text(100, 66, "Parches PS4", 2, P_DIM);
    for (int r = 0; r < 4; r++) {
        int ty = 130 + r * 68;
        bool on = r == g_reg;
        if (on) rframe(16, ty, 248, 56, 16, 3, P_BLUE, mix(P_BG, P_BLUE_L, 100));
        rrect(34, ty + 18, 20, 20, 6, on ? P_BLUE : P_DIM);
        { static const char *SN[4] = {"Todas", "America", "Europa", "Japon"}; text(70, ty + 12, SN[r], 2, on ? P_TEXT : P_DIM); }
        char c[12];
        snprintf(c, sizeof(c), "%d", reg_count(r));
        text(250 - text_w(c, 2), ty + 12, c, 2, on ? P_BLUE : P_DIM);
    }
    static const char *SB[3] = {"R2  Mi PS4", "Tri  Fondo", "Pad  Reporte"};
    for (int i = 0; i < 3; i++) {
        rrect(34, 430 + i * 58 + 18, 20, 20, 10, P_LINE);
        text(70, 430 + i * 58 + 12, SB[i], 2, P_DIM);
    }
    rrect(22, 884, 64, 64, 32, P_BLUE);
    text(54 - text_w("PS4", 2) / 2, 906, "PS4", 2, P_ON);
    if (g_myfw > 0) { char f[24]; snprintf(f, sizeof(f), "PS4 %d.%02d", g_myfw / 100, g_myfw % 100); text(100, 892, f, 2, P_TEXT); }
    else text(100, 892, "Mi PS4", 2, P_TEXT);
    char vs[64];
    snprintf(vs, sizeof(vs), "v%s", APP_VERSION);
    text(100, 920, vs, 2, P_DIM);
    rrect(22, 966, 236, 10, 5, P_LINE);
    rrect(22, 966, 236 * pct / 100 + (pct ? 0 : 0), 10, 5, P_BLUE);
    char sp[40];
    snprintf(sp, sizeof(sp), g_myfw > 0 ? "Sirven %d%%" : "Elige tu PS4 (R2)", pct);
    text(22, 984, sp, 2, P_DIM, 17);

    // ---- barra superior ----
    text(300, 22, "BIENVENIDO", 2, P_DIM);
    text(300, 50, "Minecraft Patches", 3, P_TEXT);
    {
        int tw = text_w(REG_LABEL[g_reg], 2) + 28;
        rrect(730, 56, tw, 36, 18, P_BLUE_B);
        text(744, 61, REG_LABEL[g_reg], 2, P_TEXT);
    }
    rframe(1290, 34, 336, 56, 28, 2, P_LINE, pnl());
    rframe(1308, 50, 18, 18, 9, 3, P_DIM, pnl());
    text(1342, 50, A.query[0] ? A.query : "Buscar (Cuad)", 2, P_DIM, 17);
    {
        char mf[40];
        if (g_myfw > 0) snprintf(mf, sizeof(mf), "Mi PS4: %d.%02d", g_myfw / 100, g_myfw % 100);
        else snprintf(mf, sizeof(mf), "Mi PS4: elegir");
        int mw = text_w(mf, 2) + 36;
        rrect(SCREEN_W - 30 - mw, 34, mw, 56, 28, g_myfw > 0 ? P_BLUE : P_BLUE_L);
        text(SCREEN_W - 30 - mw + 18, 50, mf, 2, g_myfw > 0 ? P_ON : P_TEXT);
    }

    // ---- tarjeta principal (parche elegido) ----
    int hx = 300, hy = 140, hw = 900, hh = 450;
    panel(hx, hy, hw, hh, NULL);
    rrect(hx + 480, hy + 40, 280, 280, 140, mix(pnl(), P_BLUE, 12));
    rrect(hx + 500, hy + 60, 240, 240, 120, mix(pnl(), P_BLUE, 34));
    rrect(hx + 560, hy + 90, 150, 150, 75, mix(pnl(), P_BLUE, 20));
    for (int i = 0; i < 22; i++) {
        int bh = 50 + (int)(hsh(i + 40) % 170), bx = hx + 300 + i * 26;
        if (bx + 24 > hx + hw - 22) break;
        rrect(bx, hy + hh - 6 - bh, 24, bh, 4, mix(pnl(), P_BLUE, 10 + (int)(hsh(i + 70) % 14)));
    }
    if (cur) {
        const Item &it = *cur;
        rrect(hx + 40, hy + 32, text_w("AHORA ELEGIDO", 2) + 28, 36, 18, P_BLUE_B);
        text(hx + 54, hy + 37, "AHORA ELEGIDO", 2, P_TEXT);
        text(hx + 40, hy + 76, it.ver[0] ? it.ver : "?", 9, curBad ? P_DIM : P_TEXT, 6);
        if (it.mc[0]) {
            char mcb[32];
            snprintf(mcb, sizeof(mcb), "Minecraft %s", it.mc);
            text(hx + 40, hy + 186, mcb, 4, P_BLUE);
        }
        char sz[24], l[96];
        fmt_size(it.size, sz, sizeof(sz));
        snprintf(l, sizeof(l), "%s  -  %.9s  -  %s", it.author[0] ? it.author : "Minecraft", it.id, sz);
        text(hx + 40, hy + 246, l, 2, P_TEXT, 40);
        text(hx + 40, hy + 278, it.file, 2, P_DIM, 38);
        if (it.fw[0]) {
            char fwb[48];
            if (g_myfw > 0 && curBad) snprintf(fwb, sizeof(fwb), "Pide PS4 %s - no sirve", it.fw);
            else if (g_myfw > 0) snprintf(fwb, sizeof(fwb), "Pide PS4 %s - sirve", it.fw);
            else snprintf(fwb, sizeof(fwb), "Pide PS4 %s", it.fw);
            int fw_ = text_w(fwb, 2) + 32;
            rrect(hx + 40, hy + 318, fw_, 40, 20, g_myfw > 0 ? (curBad ? P_BAD : P_OK) : P_BLUE_B);
            text(hx + 56, hy + 324, fwb, 2, g_myfw > 0 ? P_ON : P_TEXT);
        }
        rrect(hx + 40, hy + 374, 330, 60, 30, curBad ? P_DIM : P_BLUE);
        text(hx + 40 + (330 - text_w("X  DESCARGAR", 3)) / 2, hy + 383, "X  DESCARGAR", 3, P_ON);
        // panel interior: compatibilidad
        int px = hx + hw - 252, py = hy + 24;
        rframe(px, py, 230, hh - 48, 20, 2, P_LINE, mix(pnl(), P_BG, 50));
        text(px + 18, py + 14, "COMPATIBLE", 2, P_TEXT);
        draw_ring(px + 115, py + 130, 58, 14, pct, P_LINE, P_BLUE);
        char pc[16];
        snprintf(pc, sizeof(pc), g_myfw > 0 ? "%d%%" : "?", pct);
        text(px + 115 - text_w(pc, 3) / 2, py + 118, pc, 3, P_TEXT);
        text(px + 18, py + 210, "TAMANO", 2, P_DIM);
        text(px + 18, py + 236, sz, 2, P_TEXT);
        text(px + 18, py + 276, "PIDE PS4", 2, P_DIM);
        text(px + 18, py + 302, it.fw[0] ? it.fw : "?", 2, curBad ? P_BAD : P_TEXT);
        text(px + 18, py + 342, "MINECRAFT", 2, P_DIM);
        text(px + 18, py + 368, it.mc[0] ? it.mc : "?", 2, P_BLUE);
    } else if (!A.busy) {
        text(hx + 40, hy + 60, A.catLoaded && A.catN == 0 ? "No hay parches todavia." : "Sin resultados en esta region.", 3, P_TEXT);
        if (A.catLoaded && A.catN == 0) text(hx + 40, hy + 110, "Ejecuta Actualizar parches en GitHub Actions y pulsa Options.", 2, P_DIM);
    }

    // ---- coleccion (lista de parches) ----
    panel(1230, 140, 660, 450, "MIS PARCHES");
    {
        char c[24];
        snprintf(c, sizeof(c), "%d versiones", A.n);
        text(1230 + 660 - 22 - text_w(c, 2), 154, c, 2, P_BLUE);
    }
    if (A.n > 0) {
        int rows = (A.n + GRID_COLS - 1) / GRID_COLS;
        for (int r = 0; r < GRID_ROWS; r++) {
            int idx = (A.top + r) * GRID_COLS;
            if (idx >= A.n) break;
            draw_card(idx, GRID_X0, GRID_Y + r * (CARD_H + CARD_GAP), idx == A.sel);
        }
        if (rows > GRID_ROWS) {
            int h = GRID_ROWS * (CARD_H + CARD_GAP) - CARD_GAP;
            int bh = h * GRID_ROWS / rows;
            if (bh < 40) bh = 40;
            int by = GRID_Y + (h - bh) * A.top / (rows - GRID_ROWS);
            rrect(1230 + 660 - 14, GRID_Y, 6, h, 3, P_LINE);
            rrect(1230 + 660 - 14, by, 6, bh, 3, P_BLUE);
        }
    }

    // ---- tu Minecraft (cuatro tarjetas) ----
    panel(300, 608, 900, 262, "TU MINECRAFT");
    {
        int cw = (900 - 44 - 36) / 4;
        for (int k = 0; k < 4; k++) {
            int cx = 322 + k * (cw + 12), cy = 662, ch = 188;
            rframe(cx, cy, cw, ch, 18, 2, P_LINE, mix(pnl(), P_BG, 40));
            if (k < 3) {
                uint32_t rc = k == 0 ? P_BLUE : (k == 1 ? P_OK : RGB(255, 150, 60));
                rrect(cx + 14, cy + 14, 52, 52, 26, rc);
                const char *lt = k == 0 ? "A" : (k == 1 ? "E" : "J");
                text(cx + 14 + (52 - 24) / 2, cy + 26, lt, 3, P_ON);
                text(cx + 76, cy + 28, k == 0 ? "America" : (k == 1 ? "Europa" : "Japon"), 2, P_TEXT, 7);
                int best = 0;
                for (int i = 0; A.cat && i < A.catN; i++)
                    if (!strncmp(A.cat[i].id, g_inst[k].tid, 9) && ver_num(A.cat[i].ver) > best) best = ver_num(A.cat[i].ver);
                if (g_inst[k].found) {
                    char l2[24];
                    snprintf(l2, sizeof(l2), "v%d.%02d", g_inst[k].num / 100, g_inst[k].num % 100);
                    text(cx + 14, cy + 84, l2, 3, P_TEXT);
                    bool up = best > g_inst[k].num;
                    char l3[24];
                    if (up) snprintf(l3, sizeof(l3), "Hay %d.%02d", best / 100, best % 100);
                    text(cx + 14, cy + 120, up ? l3 : "Al dia", 2, up ? P_BLUE : P_OK);
                    int bp = best > 0 ? g_inst[k].num * 100 / best : 100;
                    if (bp > 100) bp = 100;
                    rrect(cx + 14, cy + ch - 28, cw - 28, 8, 4, P_LINE);
                    rrect(cx + 14, cy + ch - 28, (cw - 28) * bp / 100, 8, 4, up ? P_BLUE : P_OK);
                } else {
                    text(cx + 14, cy + 84, "No", 2, P_DIM);
                    text(cx + 14, cy + 110, "detectado", 2, P_DIM);
                }
            } else {
                rrect(cx + 14, cy + 14, 52, 52, 26, RGB(255, 150, 60));
                text(cx + 14 + 14, cy + 26, "#", 3, P_ON);
                text(cx + 76, cy + 28, "Catalogo", 2, P_TEXT, 8);
                char l[24];
                snprintf(l, sizeof(l), "%d", tot);
                text(cx + 14, cy + 66, l, 3, P_TEXT);
                snprintf(l, sizeof(l), "%d nuevos", nuevos);
                text(cx + 14, cy + 100, l, 2, nuevos ? RGB(255, 150, 60) : P_DIM, 11);
                text(cx + 14, cy + 126, "Actualizado", 2, P_DIM, 11);
                text(cx + 14, cy + 148, newest[0] ? newest : "?", 2, P_TEXT, 10);
            }
        }
    }

    // ---- perfil de Mi PS4 ----
    panel(1230, 608, 660, 262, "MI PS4");
    {
        int px = 1230, py = 608;
        draw_ring(px + 92, py + 118, 54, 12, pct, P_LINE, P_BLUE);
        char f[16];
        if (g_myfw > 0) snprintf(f, sizeof(f), "%d.%02d", g_myfw / 100, g_myfw % 100);
        else snprintf(f, sizeof(f), "?");
        text(px + 92 - text_w(f, 2) / 2, py + 106, f, 2, P_TEXT);
        text(px + 172, py + 52, g_myfw > 0 ? "Sistema de tu PS4" : "Elige tu PS4 con R2", 2, P_TEXT);
        const char *lab[4] = {"Total", "Sirven", "No sirven", "Nuevos"};
        int val[4] = {tot, good, g_myfw > 0 ? tot - good : 0, nuevos};
        for (int i = 0; i < 4; i++) {
            char v[16];
            snprintf(v, sizeof(v), "%d", val[i]);
            static const int XO[4] = {0, 100, 220, 390};
            text(px + 172 + XO[i], py + 92, v, 3, i == 2 && val[i] ? P_BAD : P_TEXT);
            text(px + 172 + XO[i], py + 132, lab[i], 2, P_DIM, 9);
        }
        // recomendado: el parche mas nuevo que si sirve en tu PS4 (en la region elegida)
        int bi = -1, bn = 0;
        for (int i = 0; A.cat && i < A.catN && g_myfw > 0; i++) {
            if (g_reg && !strstr(A.cat[i].name, REG_Q[g_reg])) continue;
            int nf = A.cat[i].fw[0] ? fw_num(A.cat[i].fw) : 0;
            if (nf <= g_myfw && ver_num(A.cat[i].ver) > bn) { bn = ver_num(A.cat[i].ver); bi = i; }
        }
        rframe(px + 22, py + 178, 616, 66, 18, 2, P_LINE, mix(pnl(), P_BG, 40));
        text(px + 40, py + 184, "RECOMENDADO PARA TI", 2, P_DIM);
        if (bi >= 0) {
            char l[96];
            snprintf(l, sizeof(l), "%s  %s  MC %s", A.cat[bi].ver, A.cat[bi].author, A.cat[bi].mc[0] ? A.cat[bi].mc : "?");
            text(px + 40, py + 210, l, 2, P_TEXT, 30);
            rrect(px + 580, py + 192, 42, 42, 21, P_BLUE);
            fill(px + 592, py + 203, 4, 20, P_ON);
            fill(px + 600, py + 203, 4, 20, P_ON);
        } else text(px + 40, py + 210, g_myfw > 0 ? "Ninguno en esta region" : "Elige tu PS4 con R2", 2, P_TEXT);
    }

    // ---- descargando / estado ----
    panel(300, 886, 900, 114, A.busy && A.dlName[0] ? "DESCARGANDO" : "ESTADO");
    {
        rrect(322, 934, 80, 52, 14, mix(P_BG, P_BLUE, 70));
        fill(358, 944, 8, 18, P_ON);
        for (int k = 0; k < 12; k++) fill(350 + k, 962 + k, 24 - 2 * k, 1, P_ON);
        if (A.busy && A.dlName[0]) {
            text(420, 928, A.dlName, 2, P_TEXT, 36);
            int dp = A.dlTotal > 0 ? (int)((long long)100 * A.dlDone / A.dlTotal) : 0;
            rrect(420, 968, 640, 10, 5, P_LINE);
            rrect(420, 968, 640 * dp / 100, 10, 5, P_BLUE);
            char l[32];
            snprintf(l, sizeof(l), "%d%%", dp);
            text(1200 - 22 - text_w(l, 3), 944, l, 3, P_TEXT);
        } else {
            char l[100];
            snprintf(l, sizeof(l), "%.46s", A.status);
            text(420, 930, l, 2, P_TEXT, 46);
            if (strlen(A.status) > 46) text(420, 960, A.status + 46, 2, P_DIM, 46);
        }
    }

    // ---- fondos ----
    panel(1230, 886, 660, 114, NULL);
    {
        char t[48];
        snprintf(t, sizeof(t), "FONDOS - %s  (Tri)", THS[g_style].name);
        text(1252, 900, t, 2, P_TEXT);
        for (int i = 0; i < 5; i++) {
            int sx = 1252 + i * 124, sy = 934;
            const Theme &q = THS[i];
            rrect(sx, sy, 112, 56, 14, i == g_style ? P_BLUE : P_LINE);
            rrect(sx + 3, sy + 3, 106, 50, 12, q.bg2);
            rrect(sx + 3, sy + 3, 106, 25, 12, q.bg);
            rrect(sx + 70, sy + 18, 24, 24, 12, q.blue);
        }
    }
    draw_busy();
    static const char *HINT[9] = {"X Bajar", "<> Region", "Cuad Buscar", "L2 Limpiar", "Opt Recarga", "L3 Update", "R2 Mi PS4", "Tri Fondo", "Pad Reporte"};
    int gap = 6;
    int px0 = 300;
    for (int i = 0; i < 9; i++) {
        int w = text_w(HINT[i], 2) + 14;
        draw_pill(px0, SCREEN_H - 62, w, HINT[i]);
        px0 += w + gap;
    }
}

static void draw_keyboard() {
    draw_header("Buscar");
    char q[80];
    snprintf(q, sizeof(q), "%s_", A.kbuf);
    fill(300, 150, 1320, 70, C_PANEL);
    text(330, 168, q, 3, C_TEXT, 40);

    if (A.mode == M_LAN && g_catN > 1) {
        char cs[80];
        snprintf(cs, sizeof(cs), "Categoria (L1/R1):  < %s >", g_cats[A.kcat].name);
        text(300, 236, cs, 2, A.kcat ? C_ACCENT : C_DIM, 70);
    }
    int cell = 100, gx = (SCREEN_W - 10 * cell) / 2, gy = 290;
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 10; c++) {
            int x = gx + c * cell, y = gy + r * (cell + 10);
            bool sel = (r == A.kr && c == A.kc);
            fill(x, y, cell - 8, cell, sel ? C_ACCENT : C_PANEL);
            char ch[2] = {KB_ROWS[r][c], 0};
            text(x + (cell - 8 - 24) / 2, y + (cell - 48) / 2, ch, 3, sel ? C_BG : C_TEXT);
        }
    }
    draw_footer("X: escribir | Cuadrado: borrar | Triangulo: espacio | L1/R1: categoria | Options: buscar | Circulo: cancelar");
}

static void draw_settings() {
    draw_header("Ajustes");
    text(200, 140, "Fuente de add-ons:", 2, C_TEXT);
    bool selMode = A.field == 0;
    fill(200, 185, 1000, 80, selMode ? C_ACCENT : C_PANEL);
    text(230, 205, A.editMode == M_GITHUB ? "GitHub (sin PC, por internet)" : "PC en mi red (server.py)", 3, selMode ? C_BG : C_TEXT);

    uint32_t lbl = A.editMode == M_LAN ? C_TEXT : C_DIM;
    text(200, 320, "Direccion del PC (solo para la fuente PC):", 2, lbl);
    int x = 200, y = 370;
    for (int i = 0; i < 5; i++) {
        char s[16];
        int v = i < 4 ? A.edit.ip[i] : A.edit.port;
        snprintf(s, sizeof(s), "%d", v);
        int w = i < 4 ? 180 : 260;
        bool sel = (i + 1) == A.field;
        fill(x, y, w, 100, sel ? C_ACCENT : C_PANEL);
        text(x + (w - text_w(s, 4)) / 2, y + 18, s, 4, sel ? C_BG : lbl);
        x += w + 10;
        if (i < 3) { text(x - 8, y + 36, ".", 4, C_DIM); }
        if (i == 3) { text(x - 8, y + 36, ":", 4, C_DIM); }
        x += 24;
    }
    text(200, 520, "Izquierda/Derecha: elegir campo   Arriba/Abajo: cambiar   L1/R1: +-10 (puerto: +-100)", 2, C_DIM);
    text(200, 560, "GitHub: lee catalog.json de tu repositorio. PC: usa server.py en tu red.", 2, C_DIM);
    draw_footer("X: guardar | Circulo: cancelar | Cuadrado: preferencias | Triangulo: ayuda");
}

static bool ends_with_ci(const char *s, const char *suf);
static const char *pack_kind_label(const PackRow &r, uint32_t *col) {
    *col = C_DIM;
    if (r.isAddon) {
        if (r.info.kind == PK_BAD) { *col = C_ERR; return "no instalable"; }
        *col = C_OK;
        return "Addon -> carpetas BP/RP";
    }
    if (!r.isMcpack) { if (ends_with_ci(r.file, ".wav")) { *col = C_OK; return "Musica de fondo (X)"; } return "archivo (solo guardado)"; }
    if (r.info.kind == PK_RES) { *col = C_OK; return "Texturas -> resource_packs"; }
    if (r.info.kind == PK_BEH) { *col = C_OK; return "Comportamiento -> behavior_packs"; }
    *col = C_ERR;
    return "no instalable";
}

static void draw_install() {
    draw_header("McPatch - Instalar en Minecraft");
    char d[300];
    snprintf(d, sizeof(d), "Descargas: %s/downloads   (Minecraft debe estar abierto)", plat_data_dir());
    text(40, 108, d, 2, C_TEXT, 100);
    char cnt[48];
    snprintf(cnt, sizeof(cnt), "%d archivo(s)", I.n);
    text(SCREEN_W - 40 - text_w(cnt, 2), 108, cnt, 2, C_DIM);

    if (I.n == 0) text(60, LIST_Y + 20, "No hay archivos descargados. Vuelve (Circulo) y descarga uno con X.", 2, C_DIM);
    for (int i = 0; i < LIST_ROWS; i++) {
        int idx = I.top + i;
        if (idx >= I.n) break;
        const PackRow &r = I.rows[idx];
        int y = LIST_Y + i * ROW_H;
        bool sel = idx == I.sel;
        if (sel) { fill(30, y - 4, SCREEN_W - 60, ROW_H - 2, C_SEL); fill(30, y - 4, 8, ROW_H - 2, C_ACC2); }
        else if (i & 1) fill(30, y - 4, SCREEN_W - 60, ROW_H - 2, mix(C_BG, C_PANEL, 55));
        text(50, y + 4, r.file, 2, sel ? C_TEXT : C_DIM, 52);
        uint32_t col;
        const char *k = pack_kind_label(r, &col);
        char sz[24];
        fmt_size(r.size, sz, sizeof(sz));
        char right[96];
        snprintf(right, sizeof(right), "%s  %s", k, sz);
        text(SCREEN_W - 50 - (int)strlen(right) * 16, y + 4, right, 2, col, 60);
    }
    if (I.n > 0) {
        const PackRow &r = I.rows[I.sel];
        char s[300] = "";
        if (r.isMcpack && r.info.kind != PK_BAD) {
            if (r.info.hasMin) snprintf(s, sizeof(s), "%s  |  Requiere Minecraft %d.%d.%d o mas nuevo", r.info.name[0] ? r.info.name : "(sin nombre)", r.info.minEng[0], r.info.minEng[1], r.info.minEng[2]);
            else snprintf(s, sizeof(s), "%s  |  Sin min_engine_version", r.info.name[0] ? r.info.name : "(sin nombre)");
        } else if (r.isMcpack) {
            snprintf(s, sizeof(s), "%s", r.info.err);
        } else if (r.isAddon && r.info.kind == PK_BAD) {
            snprintf(s, sizeof(s), "%s", r.info.err);
        } else if (r.isAddon) {
            char mn[48] = "";
            if (r.info.hasMin) snprintf(mn, sizeof(mn), "  |  Requiere Minecraft %d.%d.%d o mas nuevo", r.info.minEng[0], r.info.minEng[1], r.info.minEng[2]);
            snprintf(s, sizeof(s), "%s  |  trae %s%s", r.info.name[0] ? r.info.name : "(sin nombre)", r.info.types, mn);
        }
        text(50, LIST_Y + LIST_ROWS * ROW_H + 6, s, 2, ((r.isMcpack || r.isAddon) && r.info.kind == PK_BAD) ? C_ERR : C_DIM, 114);
    }

    if (I.installing) {
        int w = 1100, h = 160, x = (SCREEN_W - w) / 2, y = (SCREEN_H - h) / 2;
        fill(x - 4, y - 4, w + 8, h + 8, C_ACCENT);
        fill(x, y, w, h, C_PANEL);
        text(x + 40, y + 55, "Instalando... no apagues la consola", 3, C_TEXT);
    } else if (I.modal != MD_NONE) {
        int w = 1500, h = 120 + I.nlines * 44 + 70, x = (SCREEN_W - w) / 2, y = (SCREEN_H - h) / 2 - 40;
        uint32_t edge = (I.modal == MD_DONE) ? C_OK : (I.modal == MD_NOGAME || I.modal == MD_ERROR || I.modal == MD_DELETE || I.modal == MD_DELALL) ? C_ERR : C_ACCENT;
        fill(x - 4, y - 4, w + 8, h + 8, edge);
        fill(x, y, w, h, C_PANEL);
        static const char *titles[] = {"", "Minecraft no esta abierto", "Version de Minecraft", "El pack ya existe", "Listo", "No se pudo instalar", "Borrar archivo", "Borrar todo"};
        text(x + 40, y + 28, titles[I.modal], 3, edge);
        for (int i = 0; i < I.nlines; i++) text(x + 40, y + 100 + i * 44, I.line[i], 2, C_TEXT, 88);
        const char *hint = (I.modal == MD_VERSION) ? "X: instalar igual | Circulo: cancelar"
                         : (I.modal == MD_REPLACE) ? "X: reemplazar | Circulo: cancelar"
                         : (I.modal == MD_DELETE || I.modal == MD_DELALL) ? "X: borrar | Circulo: cancelar"
                         : (I.modal == MD_DONE) ? "Triangulo: volver a Minecraft | X o Circulo: cerrar"
                                                   : "X o Circulo: cerrar";
        text(x + 40, y + h - 56, hint, 2, C_DIM);
    }
    draw_footer("X: instalar | Cuad: borrar | Tri: borrar todos | L2: instalar todos | Opt: refrescar | Circ: volver");
}

// Menu de filtros y tema: tipo, version de Minecraft y color de la app.
static int filter_count() {
    int c = 0;
    for (int i = 0; i < A.catN; i++) if (item_passes_filters(A.cat[i])) c++;
    return c;
}

static void draw_filter() {
    draw_header("McPatch - Filtros y tema");
    char val[5][64];
    snprintf(val[0], sizeof(val[0]), "%s", TYPE_LABEL[g_fType]);
    if (g_fVer[0]) snprintf(val[1], sizeof(val[1]), "%s.x", g_fVer);
    else snprintf(val[1], sizeof(val[1]), "%s", g_verN ? "Todas" : "Todas (aun sin versiones)");
    snprintf(val[2], sizeof(val[2]), "%s", GSORT_LABEL[g_fSort]);
    snprintf(val[3], sizeof(val[3]), "%s", SET_LABEL[g_fSet]);
    snprintf(val[4], sizeof(val[4]), "%s", THEMES[g_theme].name);
    static const char *lbl[5] = {"Tipo de add-on", "Version de Minecraft", "Ordenar por", "Mostrar", "Tema de color"};
    static const char *hint[5] = {"Texturas = resource packs. Addons = comportamiento, mobs, items.",
                                  "Solo packs hechos para esa version (1.21.x incluye 1.21.0, 1.21.50...).",
                                  "Descargas, fecha y tamano salen del catalogo (ejecuta Build catalog si faltan).",
                                  "Favoritos: R3 en la lista. Novedades: lo ultimo subido. Populares: los mas bajados (60 de cada uno).",
                                  "Cambia al instante y se guarda."};
    for (int i = 0; i < 5; i++) {
        int y = 112 + i * 128;
        bool sel = g_fRow == i;
        if (sel) fill_vgrad(200, y, 1520, 112, C_ACCENT, mix(C_ACCENT, C_BG, 30));
        else fill_vgrad(200, y, 1520, 112, mix(C_PANEL, C_TEXT, 7), C_PANEL);
        fill(200, y, 12, 112, sel ? C_TEXT : C_ACC2);
        text(240, y + 12, lbl[i], 2, sel ? C_BG : C_DIM);
        text(240, y + 42, val[i], 4, sel ? C_BG : C_TEXT, 30);
        if (sel) text(1560, y + 42, "<  >", 4, C_BG);
        if (i == 4) {  // muestras de todos los temas
            for (int t = 0; t < NTHEMES; t++) {
                int sx = 700 + t * 62;
                if (t == g_theme) fill(sx - 4, y + 18, 54, 76, sel ? C_BG : C_ACCENT);
                fill(sx, y + 22, 46, 68, C3(THEMES[t].bg2));
                fill(sx, y + 22, 46, 18, C3(THEMES[t].panel));
                fill(sx + 5, y + 50, 24, 26, C3(THEMES[t].acc));
                fill(sx + 33, y + 50, 9, 26, C3(THEMES[t].acc2));
            }
        }
    }
    char info[120];
    snprintf(info, sizeof(info), "%d de %d add-ons con este filtro", filter_count(), A.catN);
    text(200, 770, info, 3, C_OK);
    text(200, 820, hint[g_fRow], 2, C_DIM, 110);
    draw_footer("Arriba/Abajo: fila | Izq/Der: cambiar | X o Circulo: aplicar y volver | Triangulo: quitar filtros");
}

#include "ui2.h"
#include "upload.h"

// ---------- marca de agua del autor ----------
// Se dibuja al final de render(): sale en TODAS las pantallas (y en las grabaciones). Va en el hueco del encabezado,
// entre el titulo y el chip de "Fuente", para no tapar nada. Usa los colores del tema activo.
#define WM_NAME "Y4ll"
#define WM_TAG "TikTok @y4llhub"
static void draw_watermark() {
    const int sc = 2, pad = 14, gap = 12;
    int wn = text_w(WM_NAME, sc), wt = text_w(WM_TAG, sc);
    int w = pad + wn + gap + wt + pad;
    int x = 930, y = 24;
    fill(x - 4, y - 4, w + 8, 48, mix(C_BG, C_ACC2, 55));
    fill(x, y, w, 40, mix(C_PANEL, C_ACC2, 25));
    text(x + pad, y + 10, WM_NAME, sc, C_ACC2);
    text(x + pad + 1, y + 10, WM_NAME, sc, C_ACC2);  // trazo doble: el nombre se ve en negrita
    text(x + pad + wn + gap, y + 10, WM_TAG, sc, C_TEXT);
}

static void render() {
    gfx_begin();
    if (g_animBg && THEMES[g_theme].pat >= 5) anim_draw(THEMES[g_theme].pat, plat_ms(), false);
    else {
        if (g_bgTheme != g_theme) build_bg();
        if (g_bg) memcpy(FB, g_bg, (size_t)SCREEN_W * SCREEN_H * 4);
        else fill_vgrad(0, 0, SCREEN_W, SCREEN_H, C_BG, C_BG2);
    }
    if (A.scr == S_LIST) draw_list();
    else if (A.scr == S_KEYBOARD) draw_keyboard();
    else if (A.scr == S_INSTALL) draw_install();
    else if (A.scr == S_DETAIL) draw_detail();
    else if (A.scr == S_FILTER) draw_filter();
    else if (A.scr == S_SPLASH) draw_splash();
    else if (A.scr == S_HELP) draw_help();
    else if (A.scr == S_PREFS) draw_prefs();
    else if (A.scr == S_UPLOAD) draw_upload();
    else draw_settings();
    draw_watermark();
    gfx_end();
    plat_present();
}

// ---------- trabajos de red (en un hilo, para no congelar la pantalla) ----------

struct Job {
    std::atomic<int> refs;       // 2: hilo de red + hilo principal; el ultimo lo libera
    std::atomic<int> finished;
    std::atomic<bool> cancel;
    std::atomic<long> done, total;
    int kind;                    // 1 = buscar, 2 = descargar
    int mode;                    // M_GITHUB o M_LAN
    char url[420];               // modo GitHub: URL completa
    Server srv;
    char path[320];
    char finalPath[400];
    int ok;
    char err[200];
    Item *items;
    int n;
    int page, pages;             // modo PC: pagina devuelta y total
    char *raw;                   // kind 4: JSON del detalle
    char id[24];                 // kind 4: add-on pedido
    char sha1[44];               // kind 2: hash esperado (vacio: solo se comprueba el tamano)
    long expect;                 // kind 2: tamano esperado en bytes (0: no se sabe)
    bool isPkg;                  // kind 2: PKG de parche (se puede reanudar)
    std::atomic<int> phase;      // kind 2: 0 = descargando, 1 = comprobando el archivo
    char stage[80];              // kind 7 (zona de prueba): paso en curso
};
static Job *g_job = NULL;
static Item g_prevCat[MAX_ITEMS];  // catalogo anterior, para detectar novedades al actualizar
static int g_prevN = 0;

static void job_release(Job *j) {
    if (j->refs.fetch_sub(1) == 1) {
        free(j->raw);
        delete[] j->items;
        delete j;
    }
}

static bool job_progress(long done, long total, void *ctx) {
    Job *j = (Job *)ctx;
    j->done = done;
    j->total = total;
    return !j->cancel.load();
}

// Tamano real de un archivo: se mide de dos formas (sceKernelStat y fseek/ftell) porque en la PS4 los archivos
// de mas de 2 GB podrian dar un valor distinto segun el metodo. Devuelve el mayor de los dos.
static long file_size2(const char *path, long *viaStat, long *viaSeek) {
    bool d = false;
    long a = -1, b = -1;
    if (plat_stat(path, &d, &a) && d) a = -1;
    FILE *f = fopen(path, "rb");
    if (f) {
        if (fseek(f, 0, SEEK_END) == 0) b = ftell(f);
        fclose(f);
    }
    if (viaStat) *viaStat = a;
    if (viaSeek) *viaSeek = b;
    return a > b ? a : b;
}

// Registro de la descarga en /data/mcpatch_log.txt (se puede leer por FTP) para diagnosticar fallos.
static void dl_log(const char *fmt, ...) {
    FILE *f = fopen("/data/mcpatch_log.txt", "ab");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

// ---- Zona de prueba: comprueba descarga, reanudacion y escritura de >2 GB sin bajar un parche entero ----
#define TEST_NET_BYTES (8L * 1024 * 1024)
#define TEST_BIG_BYTES 2500000000L
static long g_testLimit = 0;
static bool test_progress(long done, long total, void *ctx) {
    Job *j = (Job *)ctx;
    j->done = done;
    if (total > 0) j->total = total;
    return done < g_testLimit && !j->cancel.load();
}

static void run_selftest(Job *j) {
    const char *fa = "/data/pkg/_prueba_red.bin", *fb = "/data/pkg/_prueba_disco.bin";
    mkdir_p("/data/pkg");
    char r1[40] = "?", r2[40] = "?", r3[40] = "?";
    char e[200];
    long ls, lk;
    dl_log("=== zona de prueba: %s", j->url);

    // 1) red: se baja solo el inicio del parche y se corta
    snprintf(j->stage, sizeof(j->stage), "Prueba 1/3: bajando los primeros 8 MB");
    remove(fa);
    long n1 = 0;
    {
        FILE *f = fopen(fa, "wb");
        e[0] = 0;
        j->done = 0;
        j->total = TEST_NET_BYTES;
        g_testLimit = TEST_NET_BYTES;
        g_plat_range_from = 0;
        int st = f ? fetch(j->url, NULL, NULL, 0, f, test_progress, j, e, sizeof(e)) : -2;
        if (f) fclose(f);
        n1 = file_size2(fa, &ls, &lk);
        dl_log("red: estado=%d disco=%ld seek=%ld contados=%ld err=[%s]", st, ls, lk, (long)j->done, e);
        if (!f) snprintf(r1, sizeof(r1), "NO CREA ARCHIVO");
        else if (n1 >= TEST_NET_BYTES && ls == lk) snprintf(r1, sizeof(r1), "OK");
        else if (n1 < TEST_NET_BYTES) snprintf(r1, sizeof(r1), "FALLA (%ld bytes)", n1);
        else snprintf(r1, sizeof(r1), "MIDE DISTINTO %ld/%ld", ls, lk);
    }

    // 2) reanudar: se pide el siguiente trozo con Range y el archivo debe crecer, no empezar de cero
    snprintf(j->stage, sizeof(j->stage), "Prueba 2/3: reanudando desde donde quedo");
    if (n1 >= TEST_NET_BYTES) {
        FILE *f = fopen(fa, "ab");
        e[0] = 0;
        j->done = n1;
        g_testLimit = n1 + TEST_NET_BYTES;
        g_plat_range_from = n1;
        int st = f ? fetch(j->url, NULL, NULL, 0, f, test_progress, j, e, sizeof(e)) : -2;
        g_plat_range_from = 0;
        if (f) fclose(f);
        long n2 = file_size2(fa, &ls, &lk);
        dl_log("reanudar: desde=%ld estado=%d disco=%ld seek=%ld contados=%ld err=[%s]", n1, st, ls, lk, (long)j->done, e);
        if (n2 >= n1 + TEST_NET_BYTES) snprintf(r2, sizeof(r2), "OK");
        else if (n2 <= TEST_NET_BYTES + 65536) snprintf(r2, sizeof(r2), "SERVIDOR IGNORA RANGO");
        else snprintf(r2, sizeof(r2), "FALLA (%ld)", n2);
    } else snprintf(r2, sizeof(r2), "SALTADA");
    remove(fa);

    // 3) disco: se escriben 2,5 GB (mas de 2^31 bytes) y se mide el archivo
    snprintf(j->stage, sizeof(j->stage), "Prueba 3/3: escribiendo 2,5 GB en el disco");
    {
        remove(fb);
        FILE *f = fopen(fb, "wb");
        j->done = 0;
        j->total = TEST_BIG_BYTES;
        long wr = 0;
        bool werr = false;
        if (!f) werr = true;
        else {
            int fd = fileno(f);
            char *buf = (char *)malloc(1 << 20);
            if (!buf) werr = true;
            else {
                memset(buf, 0x5A, 1 << 20);
                while (wr < TEST_BIG_BYTES && !j->cancel.load()) {
                    long chunk = TEST_BIG_BYTES - wr < (1 << 20) ? TEST_BIG_BYTES - wr : (1 << 20);
                    long w = fd >= 0 ? (long)write(fd, buf, (size_t)chunk) : (long)fwrite(buf, 1, (size_t)chunk, f);
                    if (w != chunk) { werr = true; break; }
                    wr += w;
                    j->done = wr;
                }
                free(buf);
            }
            fclose(f);
        }
        long n3 = file_size2(fb, &ls, &lk);
        dl_log("disco: escritos=%ld disco=%ld seek=%ld error=%d", wr, ls, lk, werr ? 1 : 0);
        if (werr) snprintf(r3, sizeof(r3), "NO ESCRIBE (%ld MB)", wr >> 20);
        else if (ls == TEST_BIG_BYTES && lk == TEST_BIG_BYTES) snprintf(r3, sizeof(r3), "OK");
        else snprintf(r3, sizeof(r3), "MIDE MAL %ld/%ld", ls, lk);
        (void)n3;
        remove(fb);
    }
    snprintf(j->err, sizeof(j->err), "Prueba: red %s | reanudar %s | disco 2,5GB %s", r1, r2, r3);
    dl_log("%s", j->err);
    j->ok = 1;
}

static void job_main(Job *j) {
    if (j->kind == 7) {
        run_selftest(j);
        j->finished = 1;
        job_release(j);
        return;
    }
    if (j->kind == 4 && j->mode == M_GITHUB) {  // descripcion completa en texto
        char *txt = NULL;
        long len = 0;
        if (fetch(j->url, &txt, &len, 12000, NULL, NULL, NULL, j->err, sizeof(j->err)) == 200) { j->raw = txt; j->ok = 1; }
        else free(txt);
    } else if (j->kind == 4) {  // detalle de un add-on (modo PC)
        char *json = NULL;
        long len = 0;
        if (http_get(j->srv, j->path, &json, &len, MAX_JSON, NULL, job_progress, j, j->err, sizeof(j->err)) == 200) {
            j->raw = json;
            j->ok = 1;
        } else free(json);
    } else if (j->kind == 1 || j->kind == 3 || j->kind == 5) {
        char *json = NULL;
        long len = 0;
        int st = (j->mode == M_GITHUB)
                     ? fetch(j->url, &json, &len, MAX_JSON, NULL, job_progress, j, j->err, sizeof(j->err))
                     : http_get(j->srv, j->path, &json, &len, MAX_JSON, NULL, job_progress, j, j->err, sizeof(j->err));
        if (st == 200) {
            crumb("7 catalogo bajado");
            j->items = new Item[MAX_ITEMS];
            j->n = parse_items(json, j->items, MAX_ITEMS);
            crumb("8 catalogo leido");
            j->page = json_int(json, "\"page\":", 1);
            j->pages = json_int(json, "\"pages\":", 1);
            j->ok = 1;
        }
        free(json);
    } else {
        char part[420];
        snprintf(part, sizeof(part), "%s.part", j->finalPath);
        long have = 0;  // bytes ya bajados de una descarga anterior (se reanuda desde ahi)
        if (j->isPkg && j->mode == M_GITHUB) {
            bool d = false;
            long sz = 0;
            if (plat_stat(part, &d, &sz) && !d) have = sz;
            if (have > 0 && j->expect > 0 && have > j->expect) { remove(part); have = 0; }  // sobra: se empieza de cero
        }
        bool alreadyFull = have > 0 && j->expect > 0 && have == j->expect;  // el .part ya esta completo (solo falta comprobarlo)
        FILE *fp = NULL;
        int st = -1, stuck = 0;
        long prevSz = have;
        for (;;) {  // si el servidor corta la conexion a medias, se reanuda solo desde donde quedo
            if (alreadyFull) { st = 200; dl_log("el .part ya estaba completo (%ld bytes): se comprueba sin volver a bajar", have); break; }
            fp = fopen(part, have > 0 ? "ab" : "wb");
            if (!fp) { snprintf(j->err, sizeof(j->err), "No se pudo crear %s", part); break; }
            g_plat_range_from = have;
            st = (j->mode == M_GITHUB)
                     ? fetch(j->url, NULL, NULL, 0, fp, job_progress, j, j->err, sizeof(j->err))
                     : http_get(j->srv, j->path, NULL, NULL, 0, fp, job_progress, j, j->err, sizeof(j->err));
            g_plat_range_from = 0;
            fclose(fp);
            fp = NULL;
            {
                long ls = -1, lk = -1;
                file_size2(part, &ls, &lk);
                dl_log("intento: desde=%ld estado=%d disco=%ld seek=%ld contados=%ld total=%ld esperado=%ld err=[%s]",
                       have, st, ls, lk, (long)j->done, (long)j->total, j->expect, j->err);
            }
            if (!(j->isPkg && j->mode == M_GITHUB) || j->cancel.load() || j->expect <= 0) break;
            long sz2 = file_size2(part, NULL, NULL);
            if (sz2 < 0) break;
            if (st == 200 && sz2 >= j->expect) break;           // completo
            if (st != 200 && st != -1) break;                    // error HTTP real (404, etc.)
            if (sz2 > prevSz) stuck = 0; else if (++stuck >= 4) break;  // 4 intentos seguidos sin avanzar: se rinde
            prevSz = sz2;
            have = sz2;
            snprintf(j->err, sizeof(j->err), "%s", "");
            plat_sleep_ms(800);
        }
        if (!(j->err[0] && strstr(j->err, "No se pudo crear"))) {
            if (st != 200) {
                // Corte de red o cancelado en un PKG: se deja el .part para reanudar. Cualquier otra cosa: se borra.
                if (!(j->isPkg && st == -1)) remove(part);
            } else {
                bool good = true;
                long vs = -1, vk = -1;
                long sz = file_size2(part, &vs, &vk);
                bool countedFull = j->done >= j->expect && j->expect > 0;
                if (countedFull && sz >= 0 && sz < j->expect) {
                    // todos los bytes se escribieron sin error (la escritura lo comprueba) pero la medicion da menos: se confia en lo escrito
                    dl_log("aviso: medicion %ld menor que lo escrito %ld; se acepta lo escrito", sz, (long)j->done);
                    sz = j->expect;
                }
                if (j->expect > 0 && sz >= 0 && sz != j->expect) {
                    snprintf(j->err, sizeof(j->err), "Tamano %ld/%ld (seek %ld, cont %ld). Ver /data/mcpatch_log.txt", vs, j->expect, vk, (long)j->done);
                    if (sz > j->expect) remove(part);  // si es mas chico se conserva el .part para reanudar y poder revisarlo por FTP
                    good = false;
                }
                if (good && j->sha1[0]) {  // comprobar el contenido con SHA-1
                    j->phase = 1;
                    j->done = 0;
                    j->total = j->expect;
                    FILE *vf = fopen(part, "rb");
                    if (vf) {
                        Sha1 c;
                        sha1_init(&c);
                        static unsigned char vb[1 << 20];
                        long dn = 0;
                        size_t k;
                        bool cancelled = false;
                        while ((k = fread(vb, 1, sizeof(vb), vf)) > 0) {
                            sha1_update(&c, vb, k);
                            dn += (long)k;
                            j->done = dn;
                            if (j->cancel.load()) { cancelled = true; break; }
                        }
                        fclose(vf);
                        char hex[41];
                        sha1_final_hex(&c, hex);
                        if (cancelled) {
                            snprintf(j->err, sizeof(j->err), "comprobacion cancelada (el archivo bajado se conserva como .part)");
                            good = false;
                        } else if (strcasecmp(hex, j->sha1) != 0) {
                            snprintf(j->err, sizeof(j->err), "el archivo no coincide con el de Sony (danado). Se borro; vuelve a descargarlo");
                            remove(part);
                            good = false;
                        }
                    }
                }
                if (good) {
                    remove(j->finalPath);
                    if (rename(part, j->finalPath) == 0) j->ok = 1;
                    else snprintf(j->err, sizeof(j->err), "No se pudo renombrar a %s", j->finalPath);
                }
            }
        }
    }
    j->finished = 1;
    job_release(j);
}

static Job *job_new(int kind) {
    Job *j = new Job();
    j->refs = 2;
    j->finished = 0;
    j->cancel = false;
    j->done = 0;
    j->total = 0;
    j->kind = kind;
    j->mode = A.mode;
    j->url[0] = 0;
    j->srv = A.srv;
    j->path[0] = 0;
    j->finalPath[0] = 0;
    j->ok = 0;
    j->err[0] = 0;
    j->items = NULL;
    j->n = 0;
    j->page = 1;
    j->pages = 1;
    j->raw = NULL;
    j->id[0] = 0;
    j->sha1[0] = 0;
    j->expect = 0;
    j->isPkg = false;
    j->phase = 0;
    j->stage[0] = 0;
    return j;
}

static void job_start(Job *j) {
    g_job = j;
    g_busyKind = j->kind;
    A.busy = true;
    A.jobStart = plat_ms();
    try {
        std::thread(job_main, j).detach();
    } catch (...) {
        g_job = NULL;
        A.busy = false;
        A.dlName[0] = 0;
        set_status(C_ERR, "No se pudo iniciar el hilo de red");
        job_release(j);
        job_release(j);
    }
}

static void lower_in_place(char *t) {
    for (; *t; t++) if (*t >= 'A' && *t <= 'Z') *t = (char)(*t + 32);
}

// Copia a la lista los add-ons del catalogo que coinciden con la busqueda (sin usar la red).
#include "favs.h"

#include "changes.h"

static void start_search(bool reload = false) {
    if (g_job) return;
    if (A.mode == M_GITHUB && A.catLoaded && !reload) { filter_catalog(); return; }
    Job *j = job_new(1);
    if (A.mode == M_GITHUB) {
        snprintf(j->url, sizeof(j->url), "%s", A.catalogUrl);
        if (!g_catSilent) set_status(C_TEXT, "Cargando catalogo...");
    } else {
        char enc[160];
        urlenc(A.query, enc, sizeof(enc));
        snprintf(j->path, sizeof(j->path), "/browse?q=%s&page=%d&sort=%s", enc, A.page < 1 ? 1 : A.page, SORT_KEY[A.sort]);
        if (A.catSel > 0 && A.catSel < g_catN) {
            size_t l = strlen(j->path);
            snprintf(j->path + l, sizeof(j->path) - l, "&cat=%s", g_cats[A.catSel].id);
        }
        set_status(C_TEXT, "Buscando...");
        th_clear_queue();
    }
    A.dlName[0] = 0;
    job_start(j);
}

static bool g_bulk = false;
static int g_bulkTotal = 0, g_bulkDone = 0;
static int g_dlIdx = -1;  // indice (en A.items) de la descarga en curso

// Al abrir la app: borra de /data/pkg los McPatch-X.pkg que ya estan instalados (version <= la actual),
// para que no queden en Package Installer despues de actualizar.
static void pkg_cleanup_cb(const char *name, void *) {
    int b[3] = {0, 0, 0}, a[3] = {0, 0, 0};
    if (strncmp(name, "McPatch-", 8) || !strstr(name, ".pkg")) return;
    sscanf(name + 8, "%d.%d.%d", &b[0], &b[1], &b[2]);
    sscanf(APP_VERSION, "%d.%d.%d", &a[0], &a[1], &a[2]);
    int cmp = 0;
    for (int i = 0; i < 3 && !cmp; i++) cmp = b[i] > a[i] ? 1 : (b[i] < a[i] ? -1 : 0);
    if (cmp <= 0) {
        char p[300];
        snprintf(p, sizeof(p), "/data/pkg/%s", name);
        remove(p);
    }
}
static void pkg_cleanup() { plat_listdir("/data/pkg", pkg_cleanup_cb, NULL); }

// ---------- actualizacion de la propia app (app_update.json junto a catalog.json) ----------
// Formato: [{"name":"1.01","summary":"que cambia","url":"McPatch.pkg","size":123456}]
struct AppUpd { bool avail; char ver[32]; char url[420]; long size; };
static AppUpd g_upd = {false, "", "", 0};
static bool g_musDl = false;  // true si la descarga en curso es la musica propia
static bool g_pkgDl = false;  // true si la descarga en curso es el PKG de la app

static void check_app_update() {
    if (g_job) return;
    if (A.mode != M_GITHUB) { set_status(C_DIM, "La actualizacion de la app solo funciona con la fuente GitHub."); return; }
    if (g_upd.avail) {
        // segunda pulsacion: bajar el PKG nuevo a /data/pkg (se instala luego desde Debug Settings > Package Installer)
        mkdir_p("/data/pkg");
        Job *j = job_new(2);
        snprintf(j->finalPath, sizeof(j->finalPath), "/data/pkg/McPatch-%s.pkg", g_upd.ver);
        snprintf(j->url, sizeof(j->url), "%s", g_upd.url);
        j->expect = g_upd.size;  // comprueba que el PKG de la app bajo completo
        snprintf(A.dlName, sizeof(A.dlName), "McPatch %s (PKG)", g_upd.ver);
        A.dlDone = 0;
        A.dlTotal = g_upd.size;
        g_bulk = false;
        g_dlIdx = -1;
        g_pkgDl = true;
        set_status(C_TEXT, "Descargando McPatch %s...", g_upd.ver);
        job_start(j);
        return;
    }
    Job *j = job_new(3);
    resolve_url(A.catalogUrl, "app_update.json", j->url, sizeof(j->url));
    A.dlName[0] = 0;
    g_updCheck = true;
    if (!g_updSilent) set_status(C_TEXT, "Buscando actualizacion de McPatch...");
    job_start(j);
}

// Musica propia: baja music/musica.wav del repo (la carpeta music/ del repo convierte solo un mp3 a ese WAV).
static void music_import() {
    if (g_job) return;
    if (A.mode != M_GITHUB) { set_status(C_DIM, "Importar musica solo funciona con la fuente GitHub."); return; }
    char dir[300];
    snprintf(dir, sizeof(dir), "%s/music", plat_data_dir());
    mkdir_p(dir);
    Job *j = job_new(2);
    snprintf(j->finalPath, sizeof(j->finalPath), "%s", g_auOwnPath);
    resolve_url(A.catalogUrl, "music/musica.wav", j->url, sizeof(j->url));
    snprintf(A.dlName, sizeof(A.dlName), "musica.wav");
    A.dlDone = 0;
    A.dlTotal = 0;
    g_bulk = false;
    g_dlIdx = -1;
    g_pkgDl = true;
    g_musDl = true;
    set_status(C_TEXT, "Descargando tu musica...");
    job_start(j);
}

// Descarga en cadena de todo lo marcado [NUEVO] / [ACTUALIZADO] (boton L2).

static int next_flagged() {
    for (int i = 0; i < A.n; i++)
        if ((A.items[i].flag == 1 || A.items[i].flag == 2) && (A.items[i].url[0] || A.mode == M_LAN)) return i;
    return -1;
}

static void start_download_idx(int idx) {
    if (g_job || idx < 0 || idx >= A.n) return;
    const Item &it = A.items[idx];
    if (A.mode == M_GITHUB && !it.url[0]) {
        set_status(C_ERR, "Esta entrada no tiene \"url\" en catalog.json");
        g_bulk = false;
        return;
    }
    g_dlIdx = idx;

    char fname[128], dir[256];
    safe_filename(it.file[0] ? it.file : it.name, fname, sizeof(fname));
    // Los parches son .pkg: van a /data/pkg para instalarlos desde Debug Settings > Package Installer.
    bool isPkg = strlen(fname) > 4 && !strcasecmp(fname + strlen(fname) - 4, ".pkg");
    if (isPkg) snprintf(dir, sizeof(dir), "/data/pkg");
    else snprintf(dir, sizeof(dir), "%s/downloads", plat_data_dir());
    mkdir_p(dir);
    g_pkgDl = isPkg;

    // .part de una descarga anterior: se reanuda desde ahi
    char partPath[430];
    snprintf(partPath, sizeof(partPath), "%s/%s.part", dir, fname);
    long partSz = 0;
    {
        bool pd = false;
        long sz = 0;
        if (isPkg && A.mode == M_GITHUB && plat_stat(partPath, &pd, &sz) && !pd && sz > 0 && (it.size <= 0 || sz < it.size)) partSz = sz;
    }
    // espacio libre: avisa antes de empezar; con X otra vez (en 6 s) se intenta igual
    if (isPkg && it.size > 0) {
        long need = it.size - partSz + 64L * 1024 * 1024;
        long freeB = plat_free_space(dir);
        if (freeB >= 0 && freeB < need) {
            static int warnIdx = -1;
            static uint64_t warnAt = 0;
            if (!(warnIdx == idx && plat_ms() - warnAt < 6000)) {
                warnIdx = idx;
                warnAt = plat_ms();
                char a1[24], b1[24];
                fmt_size(need, a1, sizeof(a1));
                fmt_size(freeB, b1, sizeof(b1));
                set_status(C_ERR, "Poco espacio: necesitas %s libres y hay %s. Pulsa X otra vez para intentarlo igual.", a1, b1);
                sfx(SFX_ERROR);
                g_bulk = false;
                return;
            }
        }
    }

    Job *j = job_new(2);
    snprintf(j->finalPath, sizeof(j->finalPath), "%s/%s", dir, fname);
    if (A.mode == M_GITHUB) snprintf(j->url, sizeof(j->url), "%s", it.url);
    else snprintf(j->path, sizeof(j->path), "/download/%s", it.id);
    j->isPkg = isPkg;
    j->expect = isPkg ? it.size : 0;
    snprintf(j->sha1, sizeof(j->sha1), "%s", isPkg ? it.sha1 : "");
    snprintf(A.dlName, sizeof(A.dlName), "%s", it.name);
    A.dlDone = partSz;
    A.dlTotal = it.size;
    if (partSz > 0) {
        char a1[24];
        fmt_size(partSz, a1, sizeof(a1));
        set_status(C_TEXT, "Reanudando %s desde %s...", fname, a1);
    } else if (g_bulk) set_status(C_TEXT, "Descargando %d de %d: %s", g_bulkDone + 1, g_bulkTotal, fname);
    else set_status(C_TEXT, "Descargando %s...", fname);
    job_start(j);
}

// Abre la pantalla de detalle del add-on seleccionado (en modo PC pide la descripcion completa).
static void open_detail() {
    if (A.n == 0) return;
    g_det = A.items[A.sel];
    snprintf(g_dVer, sizeof(g_dVer), "%s", g_det.vers[0] ? g_det.vers : g_det.ver);
    wrap_desc(g_det.summary, DCOLS);
    A.scr = S_DETAIL;
    set_status(C_DIM, "Pulsa X para descargar.");
    if (A.mode == M_GITHUB && g_det.img[0] && g_det.hasdesc && !g_job) {  // descripcion completa (desc/<img>.txt)
        Job *j = job_new(4);
        char rel[48];
        snprintf(rel, sizeof(rel), "desc/%s.txt", g_det.img);
        resolve_url(A.catalogUrl, rel, j->url, sizeof(j->url));
        snprintf(j->id, sizeof(j->id), "%s", g_det.id);
        A.dlName[0] = 0;
        job_start(j);
        return;
    }
    if (A.mode != M_LAN || g_job) return;
    th_request(g_det.id, THUMB_BIG);
    Job *j = job_new(4);
    char enc[48];
    urlenc(g_det.id, enc, sizeof(enc));
    snprintf(j->path, sizeof(j->path), "/detail/%s", enc);
    snprintf(j->id, sizeof(j->id), "%s", g_det.id);
    A.dlName[0] = 0;
    job_start(j);
}

static void start_download() {
    if (g_job || A.n == 0) return;
    g_bulk = false;
    start_download_idx(A.sel);
}

static void start_bulk() {
    if (g_job || A.n == 0) return;
    int c = 0;
    for (int i = 0; i < A.n; i++)
        if ((A.items[i].flag == 1 || A.items[i].flag == 2) && (A.items[i].url[0] || A.mode == M_LAN)) c++;
    if (!c) {
        if (A.mode == M_LAN) set_status(C_DIM, "No hay actualizaciones en esta pagina (solo se actualiza lo que ya descargaste).");
        else set_status(C_DIM, "No hay nada [NUEVO] ni [ACTUALIZADO]. Pulsa Options para buscar novedades en GitHub.");
        return;
    }
    g_bulk = true;
    g_bulkTotal = c;
    g_bulkDone = 0;
    start_download_idx(next_flagged());
}

// Se llama en cada fotograma: pasa el progreso a la pantalla y recoge el resultado.
static void job_poll() {
    Job *j = g_job;
    if (!j) return;
    A.dlDone = j->done.load();
    if (j->total.load() > 0) A.dlTotal = j->total.load();
    g_dlPhase = j->phase.load();
    if (j->kind == 7) snprintf(A.dlName, sizeof(A.dlName), "%s", j->stage);
    if (!j->finished.load()) return;
    if (j->kind == 7) {
        set_status(j->ok && !strstr(j->err, "FALLA") && !strstr(j->err, "NO ") && !strstr(j->err, "MIDE") && !strstr(j->err, "IGNORA") ? C_OK : C_ERR, "%s", j->err);
        A.busy = false; A.dlName[0] = 0; g_dlPhase = 0; g_busyKind = 0; g_job = NULL;
        job_release(j);
        return;
    }

    if (j->kind == 4 && j->mode == M_GITHUB) {
        if (j->ok && j->raw && j->raw[0] && A.scr == S_DETAIL && !strcmp(g_det.id, j->id)) wrap_desc(j->raw, DCOLS);
    } else if (j->kind == 4) {
        if (j->ok && A.scr == S_DETAIL && !strcmp(g_det.id, j->id)) {
            char desc[2000];
            json_str(j->raw, "desc", desc, sizeof(desc), true);
            json_str(j->raw, "ver", g_dVer, sizeof(g_dVer));
            json_str(j->raw, "author", g_det.author, sizeof(g_det.author));
            json_str(j->raw, "upd", g_det.upd, sizeof(g_det.upd));
            g_det.dl = json_int(j->raw, "\"dl\":", (int)g_det.dl);
            if (desc[0]) wrap_desc(desc, DCOLS);
        } else if (!j->ok) {
            set_status(C_ERR, "No pude cargar la descripcion: %s", j->err);
        }
    } else if (j->kind == 5) {  // categorias del servidor
        if (j->ok && j->n > 0) {
            g_catN = 1;
            g_cats[0].id[0] = 0;
            snprintf(g_cats[0].name, sizeof(g_cats[0].name), "Todas");
            for (int i = 0; i < j->n && g_catN < MAX_CATS; i++) {
                snprintf(g_cats[g_catN].id, sizeof(g_cats[g_catN].id), "%s", j->items[i].id);
                snprintf(g_cats[g_catN].name, sizeof(g_cats[g_catN].name), "%s", j->items[i].name);
                g_catN++;
            }
        }
    } else if (j->kind == 3) {
        bool silent = g_updSilent;
        g_updCheck = false;
        g_updSilent = false;
        if (!j->ok) {
            if (!silent) set_status(C_ERR, "No pude mirar GitHub: %s (falta app_update.json en tu repo?)", j->err);
        } else if (j->n == 0) {
            if (!silent) set_status(C_ERR, "app_update.json no tiene datos.");
        } else {
            const Item &u = j->items[0];
            int a[3] = {0, 0, 0}, b[3] = {0, 0, 0};
            sscanf(APP_VERSION, "%d.%d.%d", &a[0], &a[1], &a[2]);
            sscanf(u.name, "%d.%d.%d", &b[0], &b[1], &b[2]);
            int cmp = 0;
            for (int i = 0; i < 3 && !cmp; i++) cmp = b[i] > a[i] ? 1 : (b[i] < a[i] ? -1 : 0);
            if (cmp > 0 && u.url[0]) {
                g_upd.avail = true;
                snprintf(g_upd.ver, sizeof(g_upd.ver), "%s", u.name);
                resolve_url(j->url, u.url, g_upd.url, sizeof(g_upd.url));
                g_upd.size = u.size;
                snprintf(g_updHint, sizeof(g_updHint), "Nueva version %s (L3)", u.name);
                set_status(C_OK, "Hay version nueva %s (tienes %s): %s. Pulsa L3 para bajar el PKG.", u.name, APP_VERSION, u.summary);
            } else {
                g_upd.avail = false;
                g_updHint[0] = 0;
                if (!silent) set_status(C_OK, "McPatch %s esta al dia.", APP_VERSION);
            }
        }
    } else if (j->kind == 1) {
        if (j->ok && j->mode == M_GITHUB) {
            if (!A.cat) A.cat = new Item[MAX_ITEMS];
            g_prevN = A.catLoaded ? A.catN : 0;
            if (g_prevN > 0) memcpy(g_prevCat, A.cat, sizeof(Item) * (size_t)g_prevN);
            for (int i = 0; i < j->n; i++) {
                Item &it = j->items[i];
                if (!it.url[0] && it.file[0]) snprintf(it.url, sizeof(it.url), "addons/%s", it.file);
                if (!it.file[0] && it.url[0]) {
                    const char *b = strrchr(it.url, '/');
                    snprintf(it.file, sizeof(it.file), "%s", b ? b + 1 : it.url);
                }
                if (it.url[0]) {
                    char full[420];
                    resolve_url(j->url, it.url, full, sizeof(full));
                    snprintf(it.url, sizeof(it.url), "%s", full);
                }
                A.cat[i] = it;
            }
            int nNew = 0, nUpd = 0;
            bool wasLoaded = A.catLoaded;
            if (!wasLoaded) seen_load();
            // A.cat ya contiene lo nuevo: comparamos contra una copia de lo anterior
            mark_changes(A.cat, j->n, wasLoaded ? g_prevCat : NULL, wasLoaded ? g_prevN : 0, &nNew, &nUpd);
            seen_save(A.cat, j->n);
            A.catN = j->n;
            A.catLoaded = true;
            build_ver_list();
            // Revision automatica sin novedades: no tocamos la lista que el usuario esta viendo.
            if (!(g_catSilent && wasLoaded && nNew + nUpd == 0)) filter_catalog();
            detect_installed();
            static bool autoReg = false;
            if (!autoReg) {  // la primera vez, deja solo la region de tu Minecraft
                autoReg = true;
                int k = inst_first_found();
                if (k >= 0 && g_reg == 0) {
                    g_reg = g_inst[k].reg;
                    snprintf(A.query, sizeof(A.query), "%s", REG_Q[g_reg]);
                    filter_catalog();
                }
            }
            if (wasLoaded) {
                if (nNew + nUpd == 0) {
                    if (!g_catSilent) set_status(C_OK, "Catalogo al dia: %d parche(s), sin novedades.", A.catN);
                } else set_status(C_OK, "Hay novedades en GitHub: %d nuevo(s), %d actualizado(s). Los nuevos salen marcados.", nNew, nUpd);
            } else if (nNew + nUpd > 0) {
                set_status(C_OK, "Desde la ultima vez: %d nuevo(s), %d actualizado(s).", nNew, nUpd);
            }
        } else if (j->ok) {
            memcpy(A.items, j->items, sizeof(Item) * (size_t)j->n);
            A.n = j->n;
            A.sel = A.top = 0;
            mark_got(A.items, A.n);
            A.page = j->page < 1 ? 1 : j->page;
            A.pages = j->pages < 1 ? 1 : j->pages;
            if (A.n) set_status(C_OK, "Pagina %d de %d. Pulsa X para ver el detalle.", A.page, A.pages);
            else set_status(C_DIM, "No hay resultados para esa busqueda.");
        } else if (g_catSilent && A.catLoaded) {
            // revision automatica fallida (sin internet, etc.): se ignora y se reintenta luego
        } else {
            A.n = 0;
            set_status(C_ERR, "Error: %s", j->err); sfx(SFX_ERROR);
        }
    } else {
        if (j->ok) {
            if (g_musDl) {
                if (audio_own_load()) { g_auMusic = 1; prefs_save(); set_status(C_OK, "Listo: ahora suena tu musica."); }
                else set_status(C_ERR, "No pude usar ese archivo: debe ser un WAV de 16 bits (music/musica.wav en el repo).");
            } else if (g_pkgDl) set_status(C_OK, "PKG guardado en %s: instalalo desde Debug Settings > Package Installer.", j->finalPath);
            else set_status(C_OK, "Guardado en %s", j->finalPath);
            if (!g_bulk) sfx(SFX_DONE);
            if (A.mode == M_LAN && !g_pkgDl && g_dlIdx >= 0 && g_dlIdx < A.n) {
                got_set(A.items[g_dlIdx]);
                A.items[g_dlIdx].flag = 3;
                if (!strcmp(g_det.id, A.items[g_dlIdx].id)) g_det.flag = 3;
            } else if (g_dlIdx >= 0 && g_dlIdx < A.n) {
                // ya descargado: quita la marca de nuevo/actualizado
                const char *k = item_key(A.items[g_dlIdx]);
                for (int i = 0; A.cat && i < A.catN; i++)
                    if (!strcmp(item_key(A.cat[i]), k)) A.cat[i].flag = 0;
                A.items[g_dlIdx].flag = 0;
            }
            if (g_bulk) g_bulkDone++;
            refresh_have();
            if (g_autoInst && !g_pkgDl && !g_bulk) {  // bajar e instalar: salta a la pantalla de instalar
                g_autoInst = false;
                const char *base = strrchr(j->finalPath, '/');
                base = base ? base + 1 : j->finalPath;
                I.modal = MD_NONE;
                install_rescan();
                I.top = 0;
                for (int i = 0; i < I.n; i++) if (!strcmp(I.rows[i].file, base)) I.sel = i;
                if (I.sel >= LIST_ROWS) I.top = I.sel - LIST_ROWS + 1;
                A.scr = S_INSTALL;
                install_begin(false, false);
            }
        } else {
            set_status(C_ERR, "Error: %s", j->err); sfx(SFX_ERROR);
            g_bulk = false;
            g_autoInst = false;
        }
    }
    A.busy = false;
    A.dlName[0] = 0;
    g_dlPhase = 0;
    g_pkgDl = false;
    g_musDl = false;
    g_busyKind = 0;
    g_catSilent = false;
    g_job = NULL;
    job_release(j);
    if (g_bulk) {
        int nx = next_flagged();
        if (nx >= 0) start_download_idx(nx);
        else {
            g_bulk = false;
            set_status(C_OK, "Listo: %d add-on(s) descargado(s). Pulsa R2 para instalar.", g_bulkDone);
            sfx(SFX_DONE);
        }
    }
    static bool updAuto = false;
    if (!g_job && !g_bulk && A.scr == S_LIST) {
        if (A.mode == M_LAN && !g_catsTried) {  // categorias para el filtro del teclado
            g_catsTried = true;
            Job *c = job_new(5);
            snprintf(c->path, sizeof(c->path), "/categories");
            A.dlName[0] = 0;
            job_start(c);
        } else if (A.mode == M_GITHUB && A.catLoaded && !updAuto) {  // aviso de version nueva, sin molestar
            updAuto = true;
            g_updSilent = true;
            check_app_update();
            if (!g_job) g_updSilent = false;
        }
    }
}

// Abandona el trabajo actual. El hilo termina solo (o por timeout) y limpia lo suyo.
static void job_cancel() {
    Job *j = g_job;
    if (!j) return;
    j->cancel = true;
    g_bulk = false;
    g_job = NULL;
    g_busyKind = 0;
    A.busy = false;
    A.dlName[0] = 0;
    if (j->kind != 4 && j->kind != 5) set_status(C_DIM, "Cancelado.");
    g_updCheck = false;
    g_updSilent = false;
    g_catSilent = false;
    job_release(j);
}

#include "install_ui.h"

// Limpiar (L2): borra de /data/pkg los .part a medias y los parches que ya tienes instalados.
static void start_selftest() {
    if (g_job) return;
    if (A.mode != M_GITHUB || A.n <= 0 || A.sel < 0 || A.sel >= A.n || !A.items[A.sel].url[0]) {
        set_status(C_ERR, "Elige primero un parche de la lista para probar con su enlace.");
        return;
    }
    Job *j = job_new(7);
    snprintf(j->url, sizeof(j->url), "%s", A.items[A.sel].url);
    snprintf(A.dlName, sizeof(A.dlName), "Zona de prueba");
    A.dlDone = 0;
    A.dlTotal = 0;
    set_status(C_DIM, "Zona de prueba en marcha (usa unos 20 MB de red y escribe 2,5 GB en el disco).");
    job_start(j);
}

static void cleanup_pkgs() {
    if (g_job) return;
    detect_installed();
    long freed = 0;
    int nFiles = 0, nKept = 0;
    for (int i = 0; A.cat && i < A.catN; i++) {
        const Item &it = A.cat[i];
        if (!it.file[0]) continue;
        char p[320], pp[330];
        snprintf(p, sizeof(p), "/data/pkg/%s", it.file);
        snprintf(pp, sizeof(pp), "%s.part", p);
        bool d = false;
        long sz = 0;
        if (plat_stat(pp, &d, &sz) && !d && remove(pp) == 0) { freed += sz; nFiles++; }
        if (plat_stat(p, &d, &sz) && !d) {
            if (item_state(it) == 1) { if (remove(p) == 0) { freed += sz; nFiles++; } }
            else nKept++;
        }
    }
    if (nFiles == 0) {
        if (nKept > 0 && inst_first_found() < 0) set_status(C_DIM, "No detecto tu Minecraft, asi que no se borra ningun PKG bajado (%d guardado/s).", nKept);
        else set_status(C_DIM, "Nada que limpiar: no hay PKG ya instalados ni descargas a medias.");
        return;
    }
    char a1[24];
    fmt_size(freed, a1, sizeof(a1));
    set_status(C_OK, "Limpieza lista: %d archivo(s) borrados, %s libres.", nFiles, a1);
    sfx(SFX_DONE);
}

#include "input.h"

// ---------- main ----------

// Migas de pan: guarda en /data/mcpatch/paso.txt el ultimo paso del arranque, para saber donde se cae si la app se cierra sola.
static void crumb(const char *what) {
    char p[300];
    snprintf(p, sizeof(p), "%s/paso.txt", plat_data_dir());
    FILE *f = fopen(p, "wb");
    if (!f) return;
    fprintf(f, "%s\n", what);
    fclose(f);
}

int main(void) {
    apply_theme(0);
    (void)C_BAR;

    memset(&A, 0, sizeof(A));
    A.srv.ip[0] = 192; A.srv.ip[1] = 168; A.srv.ip[2] = 1; A.srv.ip[3] = 100;
    A.srv.port = 8080;
    A.mode = M_GITHUB;
    A.page = A.pages = 1;
    A.statusCol = C_DIM;

    if (!plat_init()) {
        // Sin video no hay nada que mostrar.
        for (;;) plat_sleep_ms(1000);
    }

    mkdir_p(plat_data_dir());
    crumb("1 video listo");
    ui_load();  // filtros y tema guardados
    pkg_cleanup();
    fav_load();
    A.statusCol = C_DIM;
    got_load();
    crumb("2 ajustes cargados");
    config_load();
    source_load();
    prefs_load();
    crumb("3 preferencias cargadas");
    snprintf(g_auOwnPath, sizeof(g_auOwnPath), "%s/music/musica.wav", plat_data_dir());
    audio_own_load();
    crumb("4 musica propia");
    plat_audio_start(audio_render);
    crumb("5 audio iniciado");
#ifdef MCPATCH_NOSPLASH
    A.scr = S_LIST;  // pruebas en PC: sin inicio ni ayuda
#else
    A.scr = S_SPLASH;
    g_splashStart = plat_ms();
#endif
    start_search();
    crumb("6 buscando catalogo");
    uint64_t lastAuto = plat_ms();

    for (;;) {
        uint32_t p = poll_input();
        job_poll();
        // Cada AUTO_CHECK_MS, con la lista abierta y sin nada en curso, mira GitHub en silencio.
        if (!g_job && !g_bulk && !A.busy && A.scr == S_LIST && A.mode == M_GITHUB && A.catLoaded &&
            plat_ms() - lastAuto > AUTO_CHECK_MS) {
            lastAuto = plat_ms();
            g_catSilent = true;
            start_search(true);
            if (!g_job) g_catSilent = false;
        }
        if (A.scr == S_SPLASH) input_splash(p);
        else if (A.scr == S_HELP) input_help(p);
        else if (A.scr == S_PREFS) input_prefs(p);
        else if (A.scr == S_UPLOAD) input_upload(p);
        else if (A.busy && !quiet_job()) {
            if (p & BTN_CIRCLE) job_cancel();
        }
        else if (A.scr == S_FILTER) input_filter(p);
        else if (A.scr == S_DETAIL) input_detail(p);
        else if (A.scr == S_LIST) input_list(p);
        else if (A.scr == S_KEYBOARD) input_keyboard(p);
        else if (A.scr == S_INSTALL) input_install(p);
        else input_settings(p);
        render();
    }
    return 0;
}
