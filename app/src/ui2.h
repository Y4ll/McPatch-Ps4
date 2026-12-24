// Pantalla de inicio (logo animado + version), ayuda con todos los botones y preferencias guardadas.
// Se incluye desde main.cpp justo antes de render().
#pragma once

// ---------- preferencias (/data/mcpatch/prefs.txt, lineas clave=valor) ----------
struct Prefs {
    int helpSeen;  // 1 = ya se mostro la ayuda la primera vez
};
static Prefs g_pf = {0};
#include "audio.h"

static void prefs_path(char *out, size_t cap) { snprintf(out, cap, "%s/prefs.txt", plat_data_dir()); }

static void prefs_save() {
    char p[300];
    prefs_path(p, sizeof(p));
    FILE *f = fopen(p, "w");
    if (!f) return;
    fprintf(f, "help=%d\nanim=%d\nsfx=%d\nmusic2=%d\nlang=%d\nmyfw=%d\nstyle=%d\n", g_pf.helpSeen, g_animBg ? 1 : 0, g_auSfxOn ? 1 : 0, g_auMusic ? 1 : 0, g_lang, g_myfw, g_style);
    fclose(f);
}

static bool prefs_load() {
    char p[300], line[80];
    prefs_path(p, sizeof(p));
    FILE *f = fopen(p, "r");
    if (!f) return false;
    while (fgets(line, sizeof(line), f)) {
        int v;
        if (sscanf(line, "help=%d", &v) == 1) g_pf.helpSeen = v ? 1 : 0;
        else if (sscanf(line, "anim=%d", &v) == 1) g_animBg = v != 0;
        else if (sscanf(line, "sfx=%d", &v) == 1) g_auSfxOn = v != 0;
        else if (sscanf(line, "music2=%d", &v) == 1) g_auMusic = v != 0;
        else if (sscanf(line, "lang=%d", &v) == 1) g_lang = v ? 1 : 0;
        else if (sscanf(line, "myfw=%d", &v) == 1) g_myfw = v;
        else if (sscanf(line, "style=%d", &v) == 1) g_style = (v >= 0 && v < 5) ? v : 0;
    }
    fclose(f);
    return true;
}

// ---------- inicio ----------
static const int SIN64[64] = {0, 10, 20, 29, 38, 47, 56, 63, 71, 77, 83, 88, 92, 96, 98, 100, 100, 100, 98, 96, 92, 88, 83, 77, 71, 63, 56, 47, 38, 29, 20, 10,
                              0, -10, -20, -29, -38, -47, -56, -63, -71, -77, -83, -88, -92, -96, -98, -100, -100, -100, -98, -96, -92, -88, -83, -77, -71, -63, -56, -47, -38, -29, -20, -10};
static int isin(int phase) { return SIN64[((phase % 64) + 64) % 64]; }  // -100..100

static uint64_t g_splashStart = 0;
#define SPLASH_MS 3200

// Bloque de Minecraft en isometrico: tapa verde, caras de tierra con motas.
static void draw_cube(int cx, int cy, int s) {
    uint32_t top = C_ACCENT, topHi = C_ACC2;
    uint32_t dirtL = RGB(134, 96, 67), dirtR = RGB(104, 74, 52), speck = RGB(86, 62, 44);
    for (int dx = 0; dx < s; dx++) {  // cara izquierda y derecha
        int yl = cy + s / 2 + dx / 2, yr = cy + s - dx / 2;
        fill(cx - s + dx, yl, 1, s, dirtL);
        fill(cx + dx, yr, 1, s, dirtR);
        fill(cx - s + dx, yl, 1, s / 5 + 6 - dx / 12, mix(top, C_BG, 25));  // flecos de pasto
        fill(cx + dx, yr, 1, s / 5 + 6 - (s - dx) / 12 + 6 - 6, mix(top, C_BG, 45));
    }
    for (int k = 0; k < 9; k++) {
        int mx = (k * 37) % (s - 16), my = (k * 53) % (s / 2) + s / 3;
        fill(cx - s + 8 + mx, cy + s / 2 + (mx + 8) / 2 + my, 10, 8, speck);
        fill(cx + 6 + mx, cy + s - (mx + 6) / 2 + my, 10, 8, mix(speck, C_BG, 20));
    }
    for (int dx = -s; dx < s; dx++) {  // tapa
        int a = dx < 0 ? -dx : dx;
        fill(cx + dx, cy + a / 2, 1, s - a, top);
        if ((dx & 15) < 8) fill(cx + dx, cy + a / 2, 1, 3, topHi);
    }
}

static void draw_splash() {
    uint64_t t = plat_ms() - g_splashStart;
    int ph = (int)(t / 40);
    fill(0, 0, SCREEN_W, SCREEN_H, P_BG);
    int cx = SCREEN_W / 2;
    // ondas suaves de fondo (circulos azul cielo que respiran)
    for (int i = 0; i < 3; i++) {
        int r = 300 + i * 150 + isin(ph + i * 12) * 14 / 100;
        uint32_t c = mix(P_BG, P_BLUE_L, 40 + i * 25);
        int cy = 400;
        for (int dy = -r; dy <= r; dy += 2) {
            int w = isqrt_i(r * r - dy * dy);
            if (cy + dy < 0 || cy + dy >= SCREEN_H) continue;
            fill(cx - w, cy + dy, w * 2, 2, c);
        }
    }
    // logo: cuadrado azul con una flecha de descarga y una bandeja (un "parche" que baja)
    int bob = isin(ph) * 12 / 100;
    int ls = 300, lx = cx - ls / 2, ly = 150 + bob;
    rrect(lx + 6, ly + 14, ls, ls, 64, mix(P_BG, P_BLUE, 30));
    rrect(lx, ly, ls, ls, 64, P_BLUE);
    int ay = ly + 52 + (isin(ph * 2) + 100) * 14 / 200;  // la flecha baja y sube
    rrect(cx - 26, ay, 52, 96, 8, P_BG);
    for (int k = 0; k < 58; k++) fill(cx - 66 + k, ay + 88 + k, 132 - 2 * k, 1, P_BG);  // punta
    rrect(lx + 54, ly + ls - 74, ls - 108, 22, 11, P_BG);  // bandeja
    // titulo: "Mc" oscuro + "Patch" azul, cada letra con un pequeno vaiven
    const char *t1 = "Mc", *t2 = "Patch";
    int sc = 10, n1 = 2, n2 = 5, x0 = cx - (n1 + n2) * 8 * sc / 2;
    for (int i = 0; i < n1 + n2; i++) {
        char ch[2] = {i < n1 ? t1[i] : t2[i - n1], 0};
        int dy = isin(ph * 2 - i * 6) * 8 / 100;
        int slide = t < 600 ? (int)((600 - t) * (i + 1)) / 10 : 0;
        text(x0 + i * 8 * sc, 520 + dy - slide, ch, sc, i < n1 ? P_TEXT : P_BLUE);
    }
    const char *sub = "Parches de Minecraft para PS4";
    text(cx - text_w(sub, 3) / 2, 690, sub, 3, P_DIM);
    char v[40];
    snprintf(v, sizeof(v), "version %s", APP_VERSION);
    int vw = text_w(v, 2) + 48;
    rrect(cx - vw / 2, 756, vw, 52, 26, P_BLUE_L);
    text(cx - text_w(v, 2) / 2, 769, v, 2, P_TEXT);
    // barra de carga redondeada
    int bw = 640, bx = cx - bw / 2, by = 850;
    rrect(bx, by, bw, 16, 8, P_LINE);
    int w = (int)(t >= SPLASH_MS ? bw : (long long)bw * t / SPLASH_MS);
    if (w >= 16) rrect(bx, by, w, 16, 8, P_BLUE);
    else if (w > 0) rrect(bx, by, 16, 16, 8, P_BLUE);
    const char *hint = "Pulsa cualquier boton";
    if (isin(ph) > 0) text(cx - text_w(hint, 2) / 2, 900, hint, 2, P_DIM);
    int sw = text_w(A.status, 2);
    text(sw / 2 < cx ? cx - sw / 2 : 20, 980, A.status, 2, P_DIM, 115);
}

static bool g_helpFirst = false;
static Screen g_helpBack = S_LIST;
static int g_helpTop = 0;

static void splash_done() {
    if (!g_pf.helpSeen) {  // primera vez: ensena los botones
        g_pf.helpSeen = 1;
        prefs_save();
        g_helpFirst = true;
        g_helpBack = S_LIST;
        g_helpTop = 0;
        A.scr = S_HELP;
    } else A.scr = S_LIST;
}

static void input_splash(uint32_t p) {
    if (p || plat_ms() - g_splashStart > SPLASH_MS + 400) splash_done();
}

// ---------- ayuda ----------
struct HelpLine { const char *key; const char *txt; };  // key == NULL: titulo de seccion
static const HelpLine HELP[] = {
    {NULL, "LISTA DE ADD-ONS"},
    {"Flechas", "Moverse por las tarjetas"},
    {"X", "Abrir el detalle (foto, descripcion y descargar)"},
    {"Cuadrado", "Buscar por nombre"},
    {"Circulo", "Filtros y tema (GitHub) / cambiar el orden (PC)"},
    {"Options", "Recargar el catalogo"},
    {"L1 / R1", "Saltar una pantalla de tarjetas (PC: cambiar de pagina)"},
    {"L2", "Bajar todo lo nuevo y actualizado"},
    {"R2", "Instalar en Minecraft"},
    {"R3", "Marcar o quitar favorito (corazon) en el pack elegido"},
    {"Touchpad", "Abrir esta ayuda"},
    {"L3", "Buscar una version nueva de McPatch"},
    {"Triangulo", "Ajustes (de donde salen los add-ons)"},
    {NULL, "DETALLE DE UN ADD-ON"},
    {"X", "Descargar (o actualizar si hay version nueva)"},
    {"Arriba / Abajo", "Leer la descripcion"},
    {"Triangulo", "Bajar e instalar en Minecraft de una vez"},
    {"Cuadrado", "Marcar o quitar favorito"},
    {"R2", "Ir a instalar en Minecraft"},
    {"Circulo", "Volver a la lista (cancela la descarga si hay una)"},
    {NULL, "SECCIONES Y MARCAS DE LA LISTA"},
    {"Mostrar", "En Filtros: Todos, Solo favoritos, Solo descargados, Novedades o Populares"},
    {"Novedades", "Los 60 packs subidos o actualizados mas recientemente"},
    {"Populares", "Los 60 packs mas descargados"},
    {"Corazon / OK", "Corazon = favorito. OK = ya descargado"},
    {NULL, "INSTALAR EN MINECRAFT (Minecraft abierto en segundo plano)"},
    {"X", "Instalar el pack elegido"},
    {"L2", "Instalar todos los packs"},
    {"Cuadrado", "Borrar el pack elegido de las descargas"},
    {"Triangulo", "Borrar todas las descargas (y, al terminar, volver a Minecraft)"},
    {"Options", "Actualizar la lista"},
    {"Circulo", "Volver"},
    {NULL, "BUSCAR (TECLADO)"},
    {"X", "Escribir la letra"},
    {"Cuadrado", "Borrar la ultima letra"},
    {"Triangulo", "Poner un espacio"},
    {"L1 / R1", "Cambiar de categoria (fuente PC)"},
    {"Options", "Buscar"},
    {"Circulo", "Cancelar"},
    {NULL, "FILTROS Y AJUSTES"},
    {"Arriba / Abajo", "Cambiar de fila"},
    {"Izq / Der", "Cambiar el valor (tipo, version, tema)"},
    {"X", "Aplicar o guardar"},
    {"Cuadrado", "En Ajustes: preferencias (fondo animado, sonidos, musica e idioma)"},
    {"Triangulo", "En Filtros: quitar filtros. En Ajustes: abrir esta ayuda"},
    {"Circulo", "Volver"},
    {NULL, "SUBIR PACKS DESDE EL TELEFONO"},
    {"Preferencias", "Ultima fila: la PS4 muestra una direccion web; abrela en el telefono y sube tus packs"},
    {"R2", "Cuando lleguen, instalalos en Minecraft"},
};
#define N_HELP ((int)(sizeof(HELP) / sizeof(HELP[0])))
#define HELP_ROWS 22

static void draw_help() {
    draw_header("McPatch - Ayuda");
    int y0 = 128, lh = 36;
    fill(40, y0 - 10, SCREEN_W - 80, HELP_ROWS * lh + 14, mix(C_BG, C_PANEL, 70));
    for (int i = 0; i < HELP_ROWS && g_helpTop + i < N_HELP; i++) {
        const HelpLine &h = HELP[g_helpTop + i];
        int y = y0 + i * lh;
        if (!h.key) {
            fill(60, y, SCREEN_W - 120, lh - 4, mix(C_PANEL, C_ACCENT, 30));
            text(76, y + 6, h.txt, 2, C_TEXT);
        } else {
            fill(76, y + 1, 330, lh - 6, C_SEL);
            text(90, y + 6, h.key, 2, C_ACC2);
            text(440, y + 6, h.txt, 2, C_TEXT, 92);
        }
    }
    if (N_HELP > HELP_ROWS) {
        int h = HELP_ROWS * lh, bh = h * HELP_ROWS / N_HELP;
        int by = y0 + (h - bh) * g_helpTop / (N_HELP - HELP_ROWS);
        fill(SCREEN_W - 36, y0, 8, h, C_PANEL);
        fill(SCREEN_W - 36, by, 8, bh, C_ACCENT);
    }
    draw_footer(g_helpFirst ? "Esta ayuda sale solo la primera vez (en Ajustes, Triangulo, la vuelves a ver) | Arriba/Abajo: leer | X o Circulo: seguir"
                            : "Arriba/Abajo: leer | L1/R1: pagina | Circulo o X: volver");
}

static void input_help(uint32_t p) {
    int maxTop = N_HELP > HELP_ROWS ? N_HELP - HELP_ROWS : 0;
    if (p & BTN_DOWN) g_helpTop = g_helpTop + 1 > maxTop ? maxTop : g_helpTop + 1;
    if (p & BTN_UP) g_helpTop = g_helpTop - 1 < 0 ? 0 : g_helpTop - 1;
    if (p & BTN_R1) g_helpTop = g_helpTop + HELP_ROWS > maxTop ? maxTop : g_helpTop + HELP_ROWS;
    if (p & BTN_L1) g_helpTop = g_helpTop - HELP_ROWS < 0 ? 0 : g_helpTop - HELP_ROWS;
    if (p & (BTN_CIRCLE | BTN_CROSS)) {
        g_helpFirst = false;
        A.scr = g_helpBack;
    }
}

// ---------- preferencias ----------
static int g_prefRow = 0;
#define N_PREF 6
static void up_start();  // upload.h
static void music_import();  // main.cpp: baja music/musica.wav de GitHub

static void pref_value(int row, char *out, size_t cap) {
    if (row == 5) { snprintf(out, cap, "%s", "Abrir"); return; }
    if (row == 4) { snprintf(out, cap, "%s", g_ownReady.load() ? "Tu musica (WAV)" : "Ninguna"); return; }
    if (row == 3) { snprintf(out, cap, "%s", g_lang ? "English" : "Espanol"); return; }
    bool b = row == 0 ? g_animBg : row == 1 ? (bool)g_auSfxOn : (bool)g_auMusic;
    snprintf(out, cap, "%s", b ? "Si" : "No");
}

static void draw_prefs() {
    draw_header("McPatch - Preferencias");
    static const char *lbl[N_PREF] = {"Fondo animado (llamas, vaporwave, bloques)", "Sonidos (cursor, descarga terminada, error)", "Musica de fondo", "Idioma / Language", "Musica propia (importar)", "Subir packs desde el telefono"};
    static const char *hint[N_PREF] = {"Quita la animacion si prefieres un fondo quieto (gasta menos). Solo afecta a los temas Llamas, Vaporwave y Bloques.",
                                       "Un tic al mover el cursor y un sonido al terminar una descarga o al fallar.",
                                       "Musica en bucle mientras usas la tienda. Quitala si prefieres silencio.",
                                       "Cambia el idioma de los menus. Language of the menus.",
                                       "X: baja tu musica de GitHub (music/musica.wav o sube un mp3 a la carpeta music). Cuadrado: quitarla y volver a la musica de siempre.",
                                       "X: la PS4 abre una web; sube tus .mcpack/.mcaddon desde el telefono (sin GitHub)."};
    for (int i = 0; i < N_PREF; i++) {
        int y = 104 + i * 140;
        bool sel = g_prefRow == i;
        if (sel) fill_vgrad(200, y, 1520, 128, C_ACCENT, mix(C_ACCENT, C_BG, 30));
        else fill_vgrad(200, y, 1520, 128, mix(C_PANEL, C_TEXT, 7), C_PANEL);
        fill(200, y, 12, 128, sel ? C_TEXT : C_ACC2);
        char v[40];
        pref_value(i, v, sizeof(v));
        text(240, y + 8, lbl[i], 2, sel ? C_BG : C_DIM);
        text(240, y + 34, v, 3, sel ? C_BG : C_TEXT);
        text(240, y + 88, hint[i], 2, sel ? C_BG : C_DIM, 92);
        if (sel) text(1500, y + 34, "<   >", 3, C_BG);
    }
    draw_footer("Arriba/Abajo: fila | Izq/Der o X: cambiar | Cuadrado: quitar musica propia | Circulo: volver (se guarda)");
}

static void input_prefs(uint32_t p) {
    if (p & BTN_DOWN) g_prefRow = g_prefRow + 1 >= N_PREF ? N_PREF - 1 : g_prefRow + 1;
    if (p & BTN_UP) g_prefRow = g_prefRow - 1 < 0 ? 0 : g_prefRow - 1;
    if (g_prefRow == 5) {
        if (p & BTN_CROSS) { up_start(); A.scr = S_UPLOAD; }
    } else if (g_prefRow == 4) {
        if (p & BTN_CROSS) music_import();
        if (p & BTN_SQUARE) {
            audio_own_unload();
            remove(g_auOwnPath);
            set_status(C_OK, "Musica propia quitada: vuelve la musica de siempre.");
        }
    } else if (p & (BTN_LEFT | BTN_RIGHT | BTN_CROSS)) {
        if (g_prefRow == 0) g_animBg = !g_animBg;
        else if (g_prefRow == 1) { g_auSfxOn = !g_auSfxOn; sfx(SFX_SELECT); }
        else if (g_prefRow == 2) g_auMusic = !g_auMusic;
        else g_lang = !g_lang;
    }
    if (p & BTN_CIRCLE) {
        prefs_save();
        A.scr = S_SETTINGS;
    }
}
