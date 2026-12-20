// Instalacion de .mcpack en Minecraft (PS4): deteccion de la ruta, lectura del manifest y copia.
//
// Ruta de destino (verificada por el usuario con Minecraft abierto):
//     /app_tmp/<CUSA>/user<ID>/games/com.mojang/{resource_packs,behavior_packs,...}
// No se usa ninguna ruta fija: se detecta cada vez. Esa carpeta solo existe mientras Minecraft esta abierto.
#pragma once
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "platform.h"

// ---------------------------------------------------------------------------------------------
// Regiones de la consola. Para ampliar, agrega aqui el CUSA nuevo (una linea).
// ---------------------------------------------------------------------------------------------
static const char *const MC_CUSA_LIST[] = {
    "CUSA00744",  // America (US / LATAM)
    "CUSA00265",  // Europa / Asia
    "CUSA00283",  // Japon
};
#define MC_CUSA_COUNT ((int)(sizeof(MC_CUSA_LIST) / sizeof(MC_CUSA_LIST[0])))

static bool mc_is_dir(const char *p) {
    bool d = false;
    long sz = 0;
    return plat_stat(p, &d, &sz) && d;
}
static bool mc_exists(const char *p) {
    bool d = false;
    long sz = 0;
    return plat_stat(p, &d, &sz);
}
// Tamano real leyendo con stdio: en la PS4 el st_size de plat_stat devuelve valores falsos (ej. 8 bytes).
static long mc_file_size(const char *p) {
    FILE *f = fopen(p, "rb");
    if (f) {
        long sz = -1;
        if (fseek(f, 0, SEEK_END) == 0) sz = ftell(f);
        fclose(f);
        if (sz >= 0) return sz;
    }
    bool d = false;
    long sz = 0;
    return plat_stat(p, &d, &sz) ? sz : -1;
}

// ---------------------------------------------------------------------------------------------
// 1) Deteccion de la ruta
// ---------------------------------------------------------------------------------------------
#define MC_MAX_TARGETS 8
struct McTargets {
    int n;
    char path[MC_MAX_TARGETS][300];  // cada una termina en ".../games/com.mojang"
};

struct McDirList {
    int n;
    char names[96][64];
};
static void mc_dirlist_cb(const char *name, void *ctx) {
    McDirList *d = (McDirList *)ctx;
    if (d->n < 96) snprintf(d->names[d->n++], sizeof(d->names[0]), "%s", name);
}
static bool mc_list(const char *dir, McDirList *out) {
    out->n = 0;
    return plat_listdir(dir, mc_dirlist_cb, out);
}

static void mc_add_target(McTargets *t, const char *base) {
    if (t->n >= MC_MAX_TARGETS) return;
    for (int i = 0; i < t->n; i++)
        if (!strcmp(t->path[i], base)) return;
    snprintf(t->path[t->n++], sizeof(t->path[0]), "%s", base);
}

// Devuelve cuantas carpetas com.mojang se encontraron (0 = Minecraft no esta abierto).
static int mc_detect(McTargets *t) {
    t->n = 0;
    const char *root = plat_apptmp_dir();
    static McDirList L, L2;  // estaticas: no caben comodas en la pila
    char dir[300], base[340], chk[400];

    // Pasos 1-3: carpetas conocidas (CUSA) -> user* -> games/com.mojang con resource_packs y behavior_packs.
    for (int c = 0; c < MC_CUSA_COUNT; c++) {
        snprintf(dir, sizeof(dir), "%s/%s", root, MC_CUSA_LIST[c]);
        if (!mc_list(dir, &L)) continue;
        for (int i = 0; i < L.n; i++) {
            if (strncmp(L.names[i], "user", 4)) continue;
            snprintf(base, sizeof(base), "%s/%s/games/com.mojang", dir, L.names[i]);
            snprintf(chk, sizeof(chk), "%s/resource_packs", base);
            if (!mc_is_dir(chk)) continue;
            snprintf(chk, sizeof(chk), "%s/behavior_packs", base);
            if (!mc_is_dir(chk)) continue;
            mc_add_target(t, base);
        }
    }
    if (t->n > 0) return t->n;

    // Paso 4: cualquier carpeta de /app_tmp que contenga games/com.mojang (directa o dentro de user*).
    if (!mc_list(root, &L)) return 0;
    for (int i = 0; i < L.n; i++) {
        snprintf(dir, sizeof(dir), "%s/%s", root, L.names[i]);
        snprintf(base, sizeof(base), "%s/games/com.mojang", dir);
        if (mc_is_dir(base)) mc_add_target(t, base);
        if (!mc_list(dir, &L2)) continue;
        for (int k = 0; k < L2.n; k++) {
            if (strncmp(L2.names[k], "user", 4)) continue;
            snprintf(base, sizeof(base), "%s/%s/games/com.mojang", dir, L2.names[k]);
            if (mc_is_dir(base)) mc_add_target(t, base);
        }
    }
    return t->n;
}

// ---------------------------------------------------------------------------------------------
// 2) Lector minimo de ZIP + inflate (para leer manifest.json sin extraer el .mcpack)
// ---------------------------------------------------------------------------------------------
namespace mcz {

// Inflate al estilo "puff" (zlib/contrib/puff): pequeno y sin dependencias.
struct State {
    const uint8_t *in;
    size_t inlen, incnt;
    uint32_t bitbuf;
    int bitcnt;
    uint8_t *out;
    size_t outlen, outcnt;
    int err;
};
struct Huff {
    short count[16];
    short symbol[288];
};

static int bits(State *s, int need) {
    uint32_t val = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->incnt >= s->inlen) { s->err = 1; return 0; }
        val |= (uint32_t)s->in[s->incnt++] << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = val >> need;
    s->bitcnt -= need;
    return (int)(val & ((1u << need) - 1));
}

static int decode(State *s, const Huff *h) {
    int len, code = 0, first = 0, count, index = 0;
    for (len = 1; len <= 15; len++) {
        code |= bits(s, 1);
        count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
        if (s->err) return -1;
    }
    return -10;
}

static int construct(Huff *h, const short *length, int n) {
    int symbol, len, left;
    short offs[16];
    for (len = 0; len <= 15; len++) h->count[len] = 0;
    for (symbol = 0; symbol < n; symbol++) h->count[length[symbol]]++;
    if (h->count[0] == n) return 0;
    left = 1;
    for (len = 1; len <= 15; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return left;
    }
    offs[1] = 0;
    for (len = 1; len < 15; len++) offs[len + 1] = (short)(offs[len] + h->count[len]);
    for (symbol = 0; symbol < n; symbol++)
        if (length[symbol] != 0) h->symbol[offs[length[symbol]]++] = (short)symbol;
    return left;
}

static int codes(State *s, const Huff *lencode, const Huff *distcode) {
    static const short lens[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27,
                                   31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const short lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const short dists[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                    193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const short dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    int symbol, len;
    unsigned dist;
    do {
        symbol = decode(s, lencode);
        if (symbol < 0) return symbol;
        if (symbol < 256) {
            if (s->outcnt == s->outlen) return 1;
            s->out[s->outcnt++] = (uint8_t)symbol;
        } else if (symbol > 256) {
            symbol -= 257;
            if (symbol >= 29) return -10;
            len = lens[symbol] + bits(s, lext[symbol]);
            symbol = decode(s, distcode);
            if (symbol < 0) return symbol;
            dist = (unsigned)(dists[symbol] + bits(s, dext[symbol]));
            if (s->err) return -1;
            if (dist > s->outcnt) return -11;
            if (s->outcnt + (size_t)len > s->outlen) return 1;
            while (len--) {
                s->out[s->outcnt] = s->out[s->outcnt - dist];
                s->outcnt++;
            }
        }
        if (s->err) return -1;
    } while (symbol != 256);
    return 0;
}

static int fixed(State *s) {
    static Huff lencode, distcode;
    static bool built = false;
    if (!built) {
        short lengths[288];
        int symbol;
        for (symbol = 0; symbol < 144; symbol++) lengths[symbol] = 8;
        for (; symbol < 256; symbol++) lengths[symbol] = 9;
        for (; symbol < 280; symbol++) lengths[symbol] = 7;
        for (; symbol < 288; symbol++) lengths[symbol] = 8;
        construct(&lencode, lengths, 288);
        for (symbol = 0; symbol < 30; symbol++) lengths[symbol] = 5;
        construct(&distcode, lengths, 30);
        built = true;
    }
    return codes(s, &lencode, &distcode);
}

static int dynamic(State *s) {
    static const short order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    short lengths[320];
    Huff lencode, distcode;
    int nlen = bits(s, 5) + 257, ndist = bits(s, 5) + 1, ncode = bits(s, 4) + 4;
    if (s->err) return -1;
    if (nlen > 286 || ndist > 30) return -3;
    int index;
    for (index = 0; index < ncode; index++) lengths[order[index]] = (short)bits(s, 3);
    for (; index < 19; index++) lengths[order[index]] = 0;
    if (construct(&lencode, lengths, 19) != 0) return -4;
    index = 0;
    while (index < nlen + ndist) {
        int symbol = decode(s, &lencode);
        if (symbol < 0) return symbol;
        if (symbol < 16) {
            lengths[index++] = (short)symbol;
        } else {
            int len = 0;
            if (symbol == 16) {
                if (index == 0) return -5;
                len = lengths[index - 1];
                symbol = 3 + bits(s, 2);
            } else if (symbol == 17) {
                symbol = 3 + bits(s, 3);
            } else {
                symbol = 11 + bits(s, 7);
            }
            if (index + symbol > nlen + ndist) return -6;
            while (symbol--) lengths[index++] = (short)len;
        }
        if (s->err) return -1;
    }
    if (lengths[256] == 0) return -9;
    int err = construct(&lencode, lengths, nlen);
    if (err && (err < 0 || nlen != lencode.count[0] + lencode.count[1])) return -7;
    err = construct(&distcode, lengths + nlen, ndist);
    if (err && (err < 0 || ndist != distcode.count[0] + distcode.count[1])) return -8;
    return codes(s, &lencode, &distcode);
}

static int stored(State *s) {
    s->bitbuf = 0;
    s->bitcnt = 0;
    if (s->incnt + 4 > s->inlen) return 2;
    unsigned len = s->in[s->incnt++];
    len |= (unsigned)s->in[s->incnt++] << 8;
    unsigned nlen = s->in[s->incnt++];
    nlen |= (unsigned)s->in[s->incnt++] << 8;
    if (len != (~nlen & 0xFFFF)) return -2;
    if (s->incnt + len > s->inlen) return 2;
    if (s->outcnt + len > s->outlen) return 1;
    memcpy(s->out + s->outcnt, s->in + s->incnt, len);
    s->incnt += len;
    s->outcnt += len;
    return 0;
}

// Devuelve true si descomprimio exactamente outlen bytes.
static bool inflate_raw(const uint8_t *in, size_t inlen, uint8_t *out, size_t outlen) {
    State s;
    memset(&s, 0, sizeof(s));
    s.in = in; s.inlen = inlen; s.out = out; s.outlen = outlen;
    int last, type, err = 0;
    do {
        last = bits(&s, 1);
        type = bits(&s, 2);
        if (s.err) return false;
        err = type == 0 ? stored(&s) : type == 1 ? fixed(&s) : type == 2 ? dynamic(&s) : -1;
        if (err != 0) return false;
    } while (!last);
    return s.outcnt == outlen;
}

static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | (rd16(p + 2) << 16); }

#define MCZ_MAX_MANIFEST (1024 * 1024)

// Lee manifest.json (el menos profundo) del zip, sin extraer nada al disco. *out se libera con free().
static bool read_manifest(const char *path, uint8_t **out, size_t *outlen, char *err, size_t ecap) {
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(err, ecap, "no se pudo abrir el archivo"); return false; }
    bool ok = false;
    uint8_t *tb = NULL, *comp = NULL, *dat = NULL;
    do {
        fseek(f, 0, SEEK_END);
        long fsz = ftell(f);
        if (fsz < 22) { snprintf(err, ecap, "no es un .mcpack valido (muy pequeno)"); break; }
        long tail = fsz < 65557 ? fsz : 65557;
        tb = (uint8_t *)malloc((size_t)tail);
        if (!tb) { snprintf(err, ecap, "sin memoria"); break; }
        fseek(f, fsz - tail, SEEK_SET);
        if (fread(tb, 1, (size_t)tail, f) != (size_t)tail) { snprintf(err, ecap, "error de lectura"); break; }
        long e = -1;
        for (long i = tail - 22; i >= 0; i--)
            if (rd32(tb + i) == 0x06054b50u) { e = i; break; }
        if (e < 0) { snprintf(err, ecap, "no es un zip valido (falta el directorio central)"); break; }
        uint32_t entries = rd16(tb + e + 10), cdoff = rd32(tb + e + 16);
        if (cdoff == 0xFFFFFFFFu) { snprintf(err, ecap, "zip64 no soportado"); break; }
        if (fseek(f, (long)cdoff, SEEK_SET) != 0) { snprintf(err, ecap, "zip danado"); break; }

        int bestDepth = 99, bestMethod = 0, bestFlags = 0;
        uint32_t bestOff = 0, bestComp = 0, bestUnc = 0;
        for (uint32_t i = 0; i < entries; i++) {
            uint8_t h[46];
            if (fread(h, 1, 46, f) != 46 || rd32(h) != 0x02014b50u) break;
            uint32_t flags = rd16(h + 8), method = rd16(h + 10);
            uint32_t csz = rd32(h + 20), usz = rd32(h + 24);
            uint32_t nl = rd16(h + 28), el = rd16(h + 30), cl = rd16(h + 32), off = rd32(h + 42);
            char name[256];
            size_t take = nl < 255 ? nl : 255;
            if (fread(name, 1, take, f) != take) break;
            name[take] = 0;
            if (fseek(f, (long)((nl - take) + el + cl), SEEK_CUR) != 0) break;
            int depth = 0;
            for (char *c = name; *c; c++) {
                if (*c == '\\') *c = '/';
                if (*c == '/') depth++;
            }
            size_t L = strlen(name);
            bool match = L >= 13 && !strcmp(name + L - 13, "manifest.json") && (L == 13 || name[L - 14] == '/');
            if (match && strncmp(name, "__MACOSX/", 9) && depth < bestDepth) {
                bestDepth = depth; bestMethod = (int)method; bestFlags = (int)flags;
                bestOff = off; bestComp = csz; bestUnc = usz;
            }
        }
        if (bestDepth == 99) { snprintf(err, ecap, "el .mcpack no tiene manifest.json"); break; }
        if (bestFlags & 1) { snprintf(err, ecap, "el manifest esta cifrado"); break; }
        if (bestComp > MCZ_MAX_MANIFEST || bestUnc > MCZ_MAX_MANIFEST) { snprintf(err, ecap, "manifest.json demasiado grande"); break; }

        uint8_t lh[30];
        if (fseek(f, (long)bestOff, SEEK_SET) != 0 || fread(lh, 1, 30, f) != 30 || rd32(lh) != 0x04034b50u) {
            snprintf(err, ecap, "zip danado (cabecera local)");
            break;
        }
        if (fseek(f, (long)(rd16(lh + 26) + rd16(lh + 28)), SEEK_CUR) != 0) { snprintf(err, ecap, "zip danado"); break; }
        comp = (uint8_t *)malloc(bestComp ? bestComp : 1);
        dat = (uint8_t *)malloc((size_t)bestUnc + 1);
        if (!comp || !dat) { snprintf(err, ecap, "sin memoria"); break; }
        if (fread(comp, 1, bestComp, f) != bestComp) { snprintf(err, ecap, "zip danado (datos truncados)"); break; }
        if (bestMethod == 0) {
            if (bestComp != bestUnc) { snprintf(err, ecap, "zip danado"); break; }
            memcpy(dat, comp, bestUnc);
        } else if (bestMethod == 8) {
            if (!inflate_raw(comp, bestComp, dat, bestUnc)) { snprintf(err, ecap, "no se pudo descomprimir manifest.json"); break; }
        } else {
            snprintf(err, ecap, "compresion %d no soportada", bestMethod);
            break;
        }
        dat[bestUnc] = 0;
        *out = dat;
        *outlen = bestUnc;
        dat = NULL;
        ok = true;
    } while (0);
    free(tb);
    free(comp);
    free(dat);
    fclose(f);
    return ok;
}

}  // namespace mcz

// ---------------------------------------------------------------------------------------------
// 3) Clasificacion por manifest.json
// ---------------------------------------------------------------------------------------------
enum { PK_NONE = 0, PK_RES = 1, PK_BEH = 2, PK_BAD = 3 };

struct McPack {
    int kind;         // PK_RES -> resource_packs, PK_BEH -> behavior_packs, PK_BAD -> no instalable (ver err)
    bool hasMin;
    int minEng[3];    // header.min_engine_version
    char name[64];    // header.name (vacio si es una clave de idioma)
    char types[48];   // tipos de modulo encontrados, para mostrar
    char uuid[40];    // header.uuid
    int ver[3];       // header.version
    char dep[4][40];  // dependencias por uuid (otros packs)
    int ndep;
    bool usesScript;  // modulo "script" o dependencia @minecraft/server (Script API)
    char err[160];
};

// --- mini escaner de JSON (suficiente para manifest.json) ---
static const char *js_ws(const char *p, const char *e) {
    while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}
// p apunta a una comilla de apertura; devuelve la comilla de cierre o NULL.
static const char *js_str_end(const char *p, const char *e) {
    for (p++; p < e; p++) {
        if (*p == '\\') { p++; continue; }
        if (*p == '"') return p;
    }
    return NULL;
}
// Valor de la primera clave con ese nombre en [b,e): puntero al valor (tras ':'), o NULL.
static const char *js_key(const char *b, const char *e, const char *key) {
    size_t kl = strlen(key);
    for (const char *p = b; p < e; p++) {
        if (*p != '"') continue;
        const char *q = js_str_end(p, e);
        if (!q) return NULL;
        if ((size_t)(q - p - 1) == kl && !strncmp(p + 1, key, kl)) {
            const char *v = js_ws(q + 1, e);
            if (v < e && *v == ':') return js_ws(v + 1, e);
        }
        p = q;
    }
    return NULL;
}
// p en '{' o '[': devuelve el puntero justo despues del cierre correspondiente.
static const char *js_block_end(const char *p, const char *e) {
    int depth = 0;
    for (; p < e; p++) {
        if (*p == '"') { p = js_str_end(p, e); if (!p) return NULL; continue; }
        if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') { if (--depth == 0) return p + 1; }
    }
    return NULL;
}

static void mc_parse_manifest(const char *s, size_t len, McPack *out) {
    memset(out, 0, sizeof(*out));
    const char *e = s + len;
    if (len >= 3 && (uint8_t)s[0] == 0xEF && (uint8_t)s[1] == 0xBB && (uint8_t)s[2] == 0xBF) s += 3;

    bool hasRes = false, hasBeh = false, hasOther = false, hasClient = false;
    const char *m = js_key(s, e, "modules");
    if (m && *m == '[') {
        const char *me = js_block_end(m, e);
        if (!me) me = e;
        for (const char *p = m; p < me; p++) {
            if (*p != '"') continue;
            const char *q = js_str_end(p, me);
            if (!q) break;
            const char *v = js_ws(q + 1, me);
            if ((size_t)(q - p - 1) == 4 && !strncmp(p + 1, "type", 4) && v < me && *v == ':') {
                v = js_ws(v + 1, me);
                if (v < me && *v == '"') {
                    const char *ve = js_str_end(v, me);
                    if (!ve) break;
                    char t[24];
                    size_t tl = (size_t)(ve - v - 1);
                    if (tl >= sizeof(t)) tl = sizeof(t) - 1;
                    memcpy(t, v + 1, tl);
                    t[tl] = 0;
                    if (!strcmp(t, "resources")) hasRes = true;
                    else if (!strcmp(t, "data") || !strcmp(t, "script")) hasBeh = true;
                    else if (!strcmp(t, "client_data")) hasClient = true;
                    else hasOther = true;
                    if (out->types[0] && strlen(out->types) + tl + 2 < sizeof(out->types)) strcat(out->types, ",");
                    if (strlen(out->types) + tl + 1 < sizeof(out->types)) strcat(out->types, t);
                    q = ve;
                }
            }
            p = q;
        }
    }

    const char *h = js_key(s, e, "header");
    if (h && *h == '{') {
        const char *he = js_block_end(h, e);
        if (!he) he = e;
        const char *mv = js_key(h, he, "min_engine_version");
        if (mv && *mv == '[') {
            const char *p = mv + 1;
            int v[3] = {0, 0, 0}, n = 0;
            while (p < he && n < 3) {
                p = js_ws(p, he);
                if (*p >= '0' && *p <= '9') {
                    v[n++] = atoi(p);
                    while (p < he && *p >= '0' && *p <= '9') p++;
                } else if (*p == ',') {
                    p++;
                } else {
                    break;
                }
            }
            if (n > 0) { out->hasMin = true; for (int i = 0; i < 3; i++) out->minEng[i] = v[i]; }
        }
        const char *vv = js_key(h, he, "version");
        if (vv && *vv == '[') {
            const char *p = vv + 1;
            int n = 0;
            while (p < he && n < 3) {
                p = js_ws(p, he);
                if (*p >= '0' && *p <= '9') { out->ver[n++] = atoi(p); while (p < he && *p >= '0' && *p <= '9') p++; }
                else if (*p == ',') p++;
                else break;
            }
        }
        const char *nm = js_key(h, he, "name");
        if (nm && *nm == '"') {
            const char *ne = js_str_end(nm, he);
            if (ne) {
                size_t nl = (size_t)(ne - nm - 1);
                if (nl >= sizeof(out->name)) nl = sizeof(out->name) - 1;
                memcpy(out->name, nm + 1, nl);
                out->name[nl] = 0;
                if (strstr(out->name, "pack.") || strchr(out->name, '\\')) out->name[0] = 0;  // clave de idioma
            }
        }
    }

    {  // uuid propio y dependencias (otros packs / Script API)
        const char *hh = js_key(s, e, "header");
        if (hh && *hh == '{') {
            const char *he2 = js_block_end(hh, e);
            if (!he2) he2 = e;
            const char *u = js_key(hh, he2, "uuid");
            if (u && *u == '"') { const char *ue = js_str_end(u, he2); if (ue && ue - u - 1 < 39) { memcpy(out->uuid, u + 1, (size_t)(ue - u - 1)); out->uuid[ue - u - 1] = 0; } }
        }
        const char *d = js_key(s, e, "dependencies");
        if (d && *d == '[') {
            const char *de = js_block_end(d, e);
            if (!de) de = e;
            for (const char *p = d + 1; p < de; p++) {
                if (*p != '{') continue;
                const char *oe = js_block_end(p, de);
                if (!oe) break;
                const char *u = js_key(p, oe, "uuid");
                const char *mn = js_key(p, oe, "module_name");
                if (mn) out->usesScript = true;
                else if (u && *u == '"' && out->ndep < 4) {
                    const char *ue = js_str_end(u, oe);
                    if (ue && ue - u - 1 < 39) { memcpy(out->dep[out->ndep], u + 1, (size_t)(ue - u - 1)); out->dep[out->ndep][ue - u - 1] = 0; out->ndep++; }
                }
                p = oe - 1;
            }
        }
        if (strstr(out->types, "script")) out->usesScript = true;
    }

    if (hasRes && hasBeh) {
        out->kind = PK_BAD;
        snprintf(out->err, sizeof(out->err), "El pack mezcla texturas y comportamiento: no se instala (decide el siguiente intento).");
    } else if (hasRes) {
        out->kind = PK_RES;
    } else if (hasBeh) {
        out->kind = PK_BEH;
    } else if (hasClient && !hasOther) {
        out->kind = PK_RES;  // solo client_data: es de recursos (interfaz/UI)
    } else {
        out->kind = PK_BAD;
        if (!out->types[0]) snprintf(out->err, sizeof(out->err), "El manifest no declara modulos (\"modules\").");
        else snprintf(out->err, sizeof(out->err), "Tipo de pack no soportado todavia: %s", out->types);
    }
}

// Abre el .mcpack, lee su manifest y lo clasifica. No extrae nada.
static void mc_pack_inspect(const char *path, McPack *out) {
    uint8_t *buf = NULL;
    size_t len = 0;
    char err[120];
    memset(out, 0, sizeof(*out));
    if (!mcz::read_manifest(path, &buf, &len, err, sizeof(err))) {
        out->kind = PK_BAD;
        snprintf(out->err, sizeof(out->err), "No se pudo leer el manifest: %s", err);
        return;
    }
    mc_parse_manifest((const char *)buf, len, out);
    free(buf);
}

// ---------------------------------------------------------------------------------------------
// 4) Version de Minecraft de la consola (opcional): /data/mcpatch/mcversion.txt con "1.26.51"
// ---------------------------------------------------------------------------------------------
static bool mc_version_load(int v[3]) {
    char p[300];
    snprintf(p, sizeof(p), "%s/mcversion.txt", plat_data_dir());
    FILE *f = fopen(p, "r");
    if (!f) return false;
    v[0] = v[1] = v[2] = 0;
    int k = fscanf(f, "%d.%d.%d", &v[0], &v[1], &v[2]);
    fclose(f);
    return k >= 1;
}
static int mc_ver_cmp(const int *a, const int *b) {
    for (int i = 0; i < 3; i++)
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}

// ---------------------------------------------------------------------------------------------
// 5) Copia (escritura directa con stdio; punto unico a cambiar si hiciera falta otro metodo)
// ---------------------------------------------------------------------------------------------
// Modo prueba: si existe /data/mcpatch/dev.txt, los packs se instalan en development_resource_packs / development_behavior_packs
// (las carpetas de desarrollo que Minecraft recarga y no valida igual que las normales).
static bool g_mcDev = false;
static const char *mc_sub(int kind) {
    if (g_mcDev) return kind == PK_RES ? "development_resource_packs" : "development_behavior_packs";
    return kind == PK_RES ? "resource_packs" : "behavior_packs";
}

// Copia TAL CUAL (misma extension .mcpack) a dir/fname, via dir/fname.part y rename.
static bool mc_copy_file(const char *src, const char *dir, const char *fname, char *err, size_t ecap) {
    char dst[460], part[470];
    snprintf(dst, sizeof(dst), "%s/%s", dir, fname);
    snprintf(part, sizeof(part), "%s.part", dst);
    FILE *in = fopen(src, "rb");
    if (!in) { snprintf(err, ecap, "no se pudo abrir %s", src); return false; }
    FILE *out = fopen(part, "wb");
    if (!out) {
        snprintf(err, ecap, "no se pudo escribir en %s (errno %d)", dir, errno);
        fclose(in);
        return false;
    }
    char *buf = (char *)malloc(64 * 1024);
    bool ok = buf != NULL;
    if (!ok) snprintf(err, ecap, "sin memoria");
    while (ok) {
        size_t n = fread(buf, 1, 64 * 1024, in);
        if (n == 0) break;
        if (fwrite(buf, 1, n, out) != n) { snprintf(err, ecap, "error al escribir en %s (errno %d)", dir, errno); ok = false; }
    }
    free(buf);
    fclose(in);
    if (fclose(out) != 0 && ok) { snprintf(err, ecap, "error al cerrar el archivo en %s (errno %d)", dir, errno); ok = false; }
    if (ok && mc_file_size(part) != mc_file_size(src)) { snprintf(err, ecap, "la copia quedo incompleta"); ok = false; }
    if (ok) {
        remove(dst);  // el reemplazo ya fue confirmado por el usuario
        if (rename(part, dst) != 0) { snprintf(err, ecap, "no se pudo renombrar a %s (errno %d)", fname, errno); ok = false; }
    }
    if (!ok) remove(part);
    return ok;
}

// Ya existe el pack en alguna de las carpetas de destino?
static bool mc_already_there(const McTargets *t, int kind, const char *fname) {
    char p[500];
    for (int i = 0; i < t->n; i++) {
        snprintf(p, sizeof(p), "%s/%s/%s", t->path[i], mc_sub(kind), fname);
        if (mc_exists(p)) return true;
    }
    return false;
}

struct McInstallResult {
    int ok, fail;
    char err[220];
};

// Instala el .mcpack en todas las carpetas detectadas.
static void mc_install(const char *src, const char *fname, int kind, const McTargets *t, McInstallResult *r) {
    r->ok = r->fail = 0;
    r->err[0] = 0;
    for (int i = 0; i < t->n; i++) {
        char dir[400], err[200] = "";
        snprintf(dir, sizeof(dir), "%s/%s", t->path[i], mc_sub(kind));
        if (!mc_is_dir(dir)) {
            snprintf(err, sizeof(err), "no existe la carpeta %s", dir);
        } else if (mc_copy_file(src, dir, fname, err, sizeof(err))) {
            r->ok++;
            continue;
        }
        r->fail++;
        if (!r->err[0]) snprintf(r->err, sizeof(r->err), "%s", err);
    }
}

// ---------------------------------------------------------------------------------------------
// 6) .mcaddon: un zip con una o varias carpetas de pack (BP / RP). Se extrae por carpetas:
//    cada carpeta con manifest.json va a behavior_packs/ o resource_packs/ segun su manifest.
//    (Igual que al renombrar el .mcaddon a .zip y copiar las carpetas a mano.)
//    Tambien acepta .mcpack sueltos dentro del .mcaddon (un nivel).
// ---------------------------------------------------------------------------------------------
#define MCA_MAX_PACKS 8
#define MCA_MAX_FILE (96u * 1024 * 1024)

struct McaEnt { char name[256]; uint32_t method, flags, csz, usz, off, crc; };
typedef bool (*McaCb)(const McaEnt &e, void *ctx);

static uint32_t mca_crc32(const uint8_t *d, size_t n) {
    static uint32_t tab[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            tab[i] = c;
        }
        init = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = tab[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static bool mca_ends_ci(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    if (a < b) return false;
    for (size_t i = 0; i < b; i++) {
        char c = s[a - b + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (c != suf[i]) return false;
    }
    return true;
}

// Recorre el directorio central. El callback puede leer del archivo (se restaura la posicion).
static bool mca_each(FILE *f, McaCb cb, void *ctx, char *err, size_t ecap) {
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    if (fsz < 22) { snprintf(err, ecap, "el archivo es muy pequeno"); return false; }
    long tail = fsz < 65557 ? fsz : 65557;
    uint8_t *tb = (uint8_t *)malloc((size_t)tail);
    if (!tb) { snprintf(err, ecap, "sin memoria"); return false; }
    fseek(f, fsz - tail, SEEK_SET);
    if (fread(tb, 1, (size_t)tail, f) != (size_t)tail) { free(tb); snprintf(err, ecap, "error de lectura"); return false; }
    long e = -1;
    for (long i = tail - 22; i >= 0; i--)
        if (mcz::rd32(tb + i) == 0x06054b50u) { e = i; break; }
    if (e < 0) { free(tb); snprintf(err, ecap, "no es un zip valido"); return false; }
    uint32_t entries = mcz::rd16(tb + e + 10), cdoff = mcz::rd32(tb + e + 16);
    free(tb);
    if (cdoff == 0xFFFFFFFFu) { snprintf(err, ecap, "zip64 no soportado"); return false; }
    long pos = (long)cdoff;
    for (uint32_t i = 0; i < entries; i++) {
        uint8_t h[46];
        if (fseek(f, pos, SEEK_SET) != 0 || fread(h, 1, 46, f) != 46 || mcz::rd32(h) != 0x02014b50u) break;
        McaEnt en;
        en.flags = mcz::rd16(h + 8); en.method = mcz::rd16(h + 10); en.crc = mcz::rd32(h + 16);
        en.csz = mcz::rd32(h + 20); en.usz = mcz::rd32(h + 24); en.off = mcz::rd32(h + 42);
        uint32_t nl = mcz::rd16(h + 28), el = mcz::rd16(h + 30), cl = mcz::rd16(h + 32);
        pos += 46 + (long)nl + (long)el + (long)cl;
        if (nl > 255) continue;
        if (fread(en.name, 1, nl, f) != nl) break;
        en.name[nl] = 0;
        for (char *c = en.name; *c; c++) if (*c == '\\') *c = '/';
        // nombres peligrosos (salir de la carpeta del pack): se ignoran
        if (en.name[0] == '/' || strstr(en.name, "../") || strstr(en.name, ":") || !strncmp(en.name, "__MACOSX/", 9)) continue;
        if (!cb(en, ctx)) return true;
    }
    return true;
}

// Lee y descomprime una entrada (malloc de usz+1; liberar con free). Verifica el CRC.
static bool mca_read(FILE *f, const McaEnt &e, uint8_t **out, char *err, size_t ecap) {
    if (e.flags & 1) { snprintf(err, ecap, "archivo cifrado dentro del addon"); return false; }
    if (e.usz > MCA_MAX_FILE || e.csz > MCA_MAX_FILE) { snprintf(err, ecap, "un archivo del addon pesa mas de 96 MB"); return false; }
    uint8_t lh[30];
    if (fseek(f, (long)e.off, SEEK_SET) != 0 || fread(lh, 1, 30, f) != 30 || mcz::rd32(lh) != 0x04034b50u ||
        fseek(f, (long)(mcz::rd16(lh + 26) + mcz::rd16(lh + 28)), SEEK_CUR) != 0) {
        snprintf(err, ecap, "zip danado (%s)", e.name);
        return false;
    }
    uint8_t *comp = (uint8_t *)malloc(e.csz ? e.csz : 1), *dat = (uint8_t *)malloc((size_t)e.usz + 1);
    bool ok = false;
    do {
        if (!comp || !dat) { snprintf(err, ecap, "sin memoria"); break; }
        if (fread(comp, 1, e.csz, f) != e.csz) { snprintf(err, ecap, "zip truncado (%s)", e.name); break; }
        if (e.method == 0) {
            if (e.csz != e.usz) { snprintf(err, ecap, "zip danado (%s)", e.name); break; }
            memcpy(dat, comp, e.usz);
        } else if (e.method == 8) {
            if (!mcz::inflate_raw(comp, e.csz, dat, e.usz)) { snprintf(err, ecap, "no se pudo descomprimir %s", e.name); break; }
        } else { snprintf(err, ecap, "compresion %u no soportada", (unsigned)e.method); break; }
        if (mca_crc32(dat, e.usz) != e.crc) { snprintf(err, ecap, "CRC incorrecto en %s", e.name); break; }
        dat[e.usz] = 0;
        ok = true;
    } while (0);
    free(comp);
    if (!ok) { free(dat); return false; }
    *out = dat;
    return true;
}

struct McaPack {
    char prefix[200];  // carpeta del pack dentro del zip ("" = raiz, "BP/" ...)
    McPack info;
    char dest[64];     // nombre de la carpeta de destino
};
struct McAddonInfo {
    int n;             // packs instalables
    int nested;        // .mcpack sueltos dentro
    int skipped;       // carpetas con manifest que no se pueden instalar
    McaPack p[MCA_MAX_PACKS];
    char err[160];
};

struct McaCollect { FILE *f; McAddonInfo *a; char err[160]; };
static bool mca_collect_cb(const McaEnt &e, void *c) {
    McaCollect *x = (McaCollect *)c;
    size_t L = strlen(e.name);
    if (L && e.name[L - 1] == '/') return true;
    if (mca_ends_ci(e.name, ".mcpack")) x->a->nested++;
    if (!(L >= 13 && !strcmp(e.name + L - 13, "manifest.json") && (L == 13 || e.name[L - 14] == '/'))) return true;
    if (x->a->n >= MCA_MAX_PACKS) return true;
    uint8_t *dat = NULL;
    char er[120] = "";
    if (e.usz > MCZ_MAX_MANIFEST || !mca_read(x->f, e, &dat, er, sizeof(er))) {
        x->a->skipped++;
        if (!x->err[0]) snprintf(x->err, sizeof(x->err), "%s", er[0] ? er : "manifest.json demasiado grande");
        return true;
    }
    McaPack &p = x->a->p[x->a->n];
    memset(&p, 0, sizeof(p));
    snprintf(p.prefix, sizeof(p.prefix), "%.*s", (int)(L - 13), e.name);
    mc_parse_manifest((const char *)dat, e.usz, &p.info);
    free(dat);
    if (p.info.kind == PK_RES || p.info.kind == PK_BEH) x->a->n++;
    else { x->a->skipped++; if (!x->err[0]) snprintf(x->err, sizeof(x->err), "%s", p.info.err); }
    return true;
}

// Sanea el nombre del archivo para usarlo como carpeta: solo letras, numeros, - y _
static void mca_base(const char *fname, char *out, size_t cap) {
    size_t w = 0;
    for (const char *c = fname; *c && w + 1 < cap && w < 40; c++) {
        if (*c == '.') {
            if (!strcasecmp(c, ".mcaddon") || !strcasecmp(c, ".mcpack")) break;
        }
        char ch = *c;
        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
        out[w++] = ok ? ch : '_';
    }
    out[w] = 0;
    if (!w) snprintf(out, cap, "addon");
}

// Lee el zip y arma la lista de packs (sin escribir nada). Quita los manifest anidados dentro de otro pack.
static void mca_inspect_file(FILE *f, const char *base, McAddonInfo *a) {
    memset(a, 0, sizeof(*a));
    McaCollect x = {f, a, ""};
    char err[120] = "";
    if (!mca_each(f, mca_collect_cb, &x, err, sizeof(err))) {
        snprintf(a->err, sizeof(a->err), "%s", err);
        return;
    }
    for (int i = 0; i < a->n; i++)  // descarta manifests dentro de la carpeta de otro pack
        for (int j = 0; j < a->n; j++) {
            if (i == j) continue;
            size_t lj = strlen(a->p[j].prefix);
            if (strlen(a->p[i].prefix) > lj && !strncmp(a->p[i].prefix, a->p[j].prefix, lj)) {
                a->p[i] = a->p[a->n - 1];
                a->n--; i--;
                break;
            }
        }
    int nb = 0, nr = 0;
    for (int i = 0; i < a->n; i++) {
        bool beh = a->p[i].info.kind == PK_BEH;
        int k = beh ? nb++ : nr++;
        if (k == 0) snprintf(a->p[i].dest, sizeof(a->p[i].dest), "%s_%s", base, beh ? "BP" : "RP");
        else snprintf(a->p[i].dest, sizeof(a->p[i].dest), "%s_%s%d", base, beh ? "BP" : "RP", k + 1);
    }
    if (a->n == 0 && a->nested == 0) {
        snprintf(a->err, sizeof(a->err), "%s", x.err[0] ? x.err : "el .mcaddon no trae ningun pack con manifest.json");
    }
}

// Resumen para la lista: out->kind = PK_BEH (instalable) o PK_BAD (con out->err); min_engine mas alta;
// out->types = "BP+RP" (lo que trae); *npacks = packs encontrados.
static void mc_addon_inspect(const char *path, const char *fname, McPack *out, int *npacks) {
    memset(out, 0, sizeof(*out));
    *npacks = 0;
    FILE *f = fopen(path, "rb");
    if (!f) { out->kind = PK_BAD; snprintf(out->err, sizeof(out->err), "No se pudo abrir el archivo"); return; }
    McAddonInfo *a = new McAddonInfo;
    char base[64];
    mca_base(fname, base, sizeof(base));
    mca_inspect_file(f, base, a);
    fclose(f);
    if (a->n == 0 && a->nested == 0) {
        out->kind = PK_BAD;
        snprintf(out->err, sizeof(out->err), "%s", a->err);
    } else {
        out->kind = PK_BEH;
        bool bp = false, rp = false;
        for (int i = 0; i < a->n; i++) {
            if (a->p[i].info.kind == PK_BEH) bp = true; else rp = true;
            if (a->p[i].info.hasMin && (!out->hasMin || mc_ver_cmp(out->minEng, a->p[i].info.minEng) < 0)) {
                out->hasMin = true;
                memcpy(out->minEng, a->p[i].info.minEng, sizeof(out->minEng));
            }
            if (!out->name[0] && a->p[i].info.name[0]) snprintf(out->name, sizeof(out->name), "%s", a->p[i].info.name);
        }
        snprintf(out->types, sizeof(out->types), "%s%s%s%s", bp ? "BP" : "", bp && rp ? "+" : "", rp ? "RP" : "",
                 a->nested ? (a->n ? "+mcpack" : "mcpack") : "");
        *npacks = a->n + a->nested;
    }
    delete a;
}

static void mca_mkdir_p(const char *path) {
    char tmp[520];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *q = tmp + 1; *q; q++)
        if (*q == '/') { *q = 0; mkdir(tmp, 0777); *q = '/'; }
    mkdir(tmp, 0777);
}

static bool mca_write(const char *path, const uint8_t *d, size_t n, char *err, size_t ecap) {
    FILE *o = fopen(path, "wb");
    if (!o) { snprintf(err, ecap, "no se pudo escribir %s (errno %d)", path, errno); return false; }
    bool ok = n == 0 || fwrite(d, 1, n, o) == n;
    if (fclose(o) != 0) ok = false;
    if (!ok) snprintf(err, ecap, "error al escribir %s (errno %d)", path, errno);
    return ok;
}

struct McaInstall {
    FILE *f;
    McAddonInfo *a;
    const char *target;   // .../games/com.mojang
    const char *base;
    int depth;
    int files[MCA_MAX_PACKS];
    int nestedOk;
    int outside;          // archivos del zip que no pertenecen a ningun pack (no se copian)
    int total;            // archivos del zip (sin carpetas)
    long bytes[MCA_MAX_PACKS];
    char outEx[3][80];    // ejemplos de archivos fuera de pack
    char err[200];
};
static int mca_install_zip(const char *zip, const char *base, const char *target, int depth, char *err, size_t ecap);

static bool mca_install_cb(const McaEnt &e, void *c) {
    McaInstall *x = (McaInstall *)c;
    if (x->err[0]) return false;
    size_t L = strlen(e.name);
    if (!L || e.name[L - 1] == '/') return true;
    x->total++;
    int best = -1;
    size_t bl = 0;
    for (int i = 0; i < x->a->n; i++) {
        size_t pl = strlen(x->a->p[i].prefix);
        if (!strncmp(e.name, x->a->p[i].prefix, pl) && (best < 0 || pl > bl)) { best = i; bl = pl; }
    }
    if (best >= 0) {
        McaPack &p = x->a->p[best];
        uint8_t *dat = NULL;
        if (!mca_read(x->f, e, &dat, x->err, sizeof(x->err))) return false;
        char path[520];
        snprintf(path, sizeof(path), "%s/%s/%s/%s", x->target, mc_sub(p.info.kind), p.dest, e.name + bl);
        char dir[520];
        snprintf(dir, sizeof(dir), "%s", path);
        char *sl = strrchr(dir, '/');
        if (sl) { *sl = 0; mca_mkdir_p(dir); }
        bool ok = mca_write(path, dat, e.usz, x->err, sizeof(x->err));
        free(dat);
        if (ok) {  // comprueba que quedo escrito completo
            long sz = mc_file_size(path);
            if (sz != (long)e.usz) {
                snprintf(x->err, sizeof(x->err), "archivo incompleto en disco: %.100s (%ld de %u bytes)", e.name, sz, (unsigned)e.usz);
                return false;
            }
            x->files[best]++;
            x->bytes[best] += (long)e.usz;
        }
        return ok;
    }
    if (!mca_ends_ci(e.name, ".mcpack")) {
        if (x->outside < 3) snprintf(x->outEx[x->outside], sizeof(x->outEx[0]), "%.79s", e.name);
        x->outside++;
    }
    if (x->depth == 0 && mca_ends_ci(e.name, ".mcpack")) {  // .mcpack suelto dentro del addon
        uint8_t *dat = NULL;
        if (!mca_read(x->f, e, &dat, x->err, sizeof(x->err))) return false;
        char tmp[400];
        snprintf(tmp, sizeof(tmp), "%s/nested.tmp", plat_data_dir());
        bool ok = mca_write(tmp, dat, e.usz, x->err, sizeof(x->err));
        free(dat);
        if (!ok) return false;
        const char *nm = strrchr(e.name, '/');
        char nb[64], sub[96];
        mca_base(nm ? nm + 1 : e.name, nb, sizeof(nb));
        snprintf(sub, sizeof(sub), "%s_%s", x->base, nb);
        char er[200] = "";
        int n = mca_install_zip(tmp, sub, x->target, 1, er, sizeof(er));
        remove(tmp);
        if (n > 0) x->nestedOk += n;
        else if (er[0]) snprintf(x->err, sizeof(x->err), "%s: %s", e.name, er);
    }
    return true;
}

// Instala los packs de un zip en un com.mojang. Devuelve cuantos packs quedaron instalados (0 = fallo, texto en err).
// Como al importar en PC/movil ("Duplicate Pack"): antes de instalar se borra la version vieja del mismo pack (mismo uuid)
// y los .mcpack/.mcaddon sueltos que Minecraft muestra como packs rotos.
static void mc_rmtree(const char *p, int depth) {
    if (depth > 12) return;
    McDirList *L = new McDirList;
    if (mc_list(p, L)) {
        for (int i = 0; i < L->n; i++) {
            char c[520];
            snprintf(c, sizeof(c), "%s/%s", p, L->names[i]);
            bool d = false; long s = 0;
            if (plat_stat(c, &d, &s) && d) mc_rmtree(c, depth + 1);
            else remove(c);
        }
    }
    delete L;
    remove(p);  // carpeta ya vacia
}
static void mc_purge_pack(const char *target, const char *sub, const char *uuid) {
    char dir[520];
    snprintf(dir, sizeof(dir), "%s/%s", target, sub);
    McDirList *L = new McDirList;
    if (mc_list(dir, L)) {
        for (int i = 0; i < L->n; i++) {
            char full[520], mf[560];
            snprintf(full, sizeof(full), "%s/%s", dir, L->names[i]);
            bool d = false; long s = 0;
            if (!plat_stat(full, &d, &s)) continue;
            if (!d) {
                if (mca_ends_ci(L->names[i], ".mcpack") || mca_ends_ci(L->names[i], ".mcaddon")) remove(full);
                continue;
            }
            if (!uuid || !uuid[0]) continue;
            snprintf(mf, sizeof(mf), "%s/manifest.json", full);
            FILE *f = fopen(mf, "rb");
            if (!f) continue;
            static char mb[16384];
            size_t n = fread(mb, 1, sizeof(mb) - 1, f);
            fclose(f);
            mb[n] = 0;
            McPack mp;
            mc_parse_manifest(mb, n, &mp);
            if (!strcmp(mp.uuid, uuid)) mc_rmtree(full, 0);
        }
    }
    delete L;
}

// Modo mundo: si existe /data/mcpatch/mundo.txt los packs se meten DENTRO del mundo (minecraftWorlds/<mundo>/behavior_packs y resource_packs)
// y se activan solos en world_behavior_packs.json / world_resource_packs.json. El texto del archivo es el nombre del mundo
// (levelname.txt); si esta vacio, se usan todos los mundos.
static bool g_mcWorldMode = false;
static char g_mcWorldName[96];
static bool g_mcWorldReg = false;  // mca_install_zip registra los packs en el mundo

static void mc_world_register(const char *world, const McAddonInfo *a) {
    for (int k = 0; k < 2; k++) {
        int kind = k ? PK_RES : PK_BEH;
        char fp[520];
        snprintf(fp, sizeof(fp), "%s/%s", world, k ? "world_resource_packs.json" : "world_behavior_packs.json");
        static char buf[8192];
        size_t n = 0;
        FILE *f = fopen(fp, "rb");
        if (f) { n = fread(buf, 1, sizeof(buf) - 400, f); fclose(f); }
        buf[n] = 0;
        bool any = false;
        for (int i = 0; i < a->n; i++) {
            const McPack &p = a->p[i].info;
            if (p.kind != kind || !p.uuid[0] || strstr(buf, p.uuid)) continue;
            char ent[160];
            snprintf(ent, sizeof(ent), "{\"pack_id\":\"%s\",\"version\":[%d,%d,%d]}", p.uuid, p.ver[0], p.ver[1], p.ver[2]);
            char *close = strrchr(buf, ']');
            if (!close) {
                snprintf(buf, sizeof(buf), "[%s]", ent);
            } else {
                bool has = strchr(buf, '{') != NULL;
                char tail[8];
                snprintf(tail, sizeof(tail), "%s", close);
                *close = 0;
                size_t l = strlen(buf);
                if (l + strlen(ent) + 8 >= sizeof(buf)) continue;
                snprintf(buf + l, sizeof(buf) - l, "%s%s]", has ? "," : "", ent);
            }
            any = true;
        }
        if (any) {
            FILE *o = fopen(fp, "wb");
            if (o) { fwrite(buf, 1, strlen(buf), o); fclose(o); }
        }
    }
}

static char g_mcaWarn[200];  // aviso si el addon trae carpetas con manifest que NO se instalaron
static int mca_install_zip(const char *zip, const char *base, const char *target, int depth, char *err, size_t ecap) {
    FILE *f = fopen(zip, "rb");
    if (!f) { snprintf(err, ecap, "no se pudo abrir %s", zip); return 0; }
    McAddonInfo *a = new McAddonInfo;
    mca_inspect_file(f, base, a);
    if (depth == 0 && a->skipped > 0) snprintf(g_mcaWarn, sizeof(g_mcaWarn), "OJO: %d pack(s) del addon no se instalaron: %.120s", a->skipped, a->err);
    int total = 0;
    if (a->n == 0 && (depth > 0 || a->nested == 0)) {
        snprintf(err, ecap, "%s", a->err[0] ? a->err : "no hay packs que instalar");
    } else {
        if (depth == 0)
            for (int i = 0; i < a->n; i++) mc_purge_pack(target, mc_sub(a->p[i].info.kind), a->p[i].info.uuid);
        McaInstall x;
        memset(&x, 0, sizeof(x));
        x.f = f; x.a = a; x.target = target; x.base = base; x.depth = depth;
        char er[120] = "";
        mca_each(f, mca_install_cb, &x, er, sizeof(er));
        for (int i = 0; i < a->n; i++) if (x.files[i] > 0) total++;
        if (g_mcWorldReg && depth == 0 && total > 0) mc_world_register(target, a);
        if (depth == 0 && !g_mcaWarn[0]) {  // avisos utiles: scripts y packs que faltan
            bool script = false;
            int missing = 0;
            char missU[40] = "";
            for (int i = 0; i < a->n; i++) {
                if (a->p[i].info.usesScript) script = true;
                for (int k = 0; k < a->p[i].info.ndep; k++) {
                    bool found = false;
                    for (int j = 0; j < a->n; j++) if (!strcmp(a->p[j].info.uuid, a->p[i].info.dep[k])) found = true;
                    if (!found) { if (!missing) snprintf(missU, sizeof(missU), "%s", a->p[i].info.dep[k]); missing++; }
                }
            }
            if (missing) snprintf(g_mcaWarn, sizeof(g_mcaWarn), "OJO: necesita otro pack que no viene aqui (id %.8s...). Busca la libreria/core del addon.", missU);
            else if (script) snprintf(g_mcaWarn, sizeof(g_mcaWarn), "OJO: este addon usa scripts: activa API beta; en PS4 puede no funcionar completo.");
        }
        if (depth == 0) {  // registro para revisar por FTP: /data/mcpatch/instalado.txt
            char lp[300];
            snprintf(lp, sizeof(lp), "%s/instalado.txt", plat_data_dir());
            FILE *lg = fopen(lp, "ab");
            if (lg) {
                fprintf(lg, "== %s -> %s\n   archivos en el zip: %d, packs: %d, fuera de packs: %d\n", base, target, x.total, a->n, x.outside);
                for (int i = 0; i < a->n; i++) fprintf(lg, "   [%s] %s%s -> %s : %d archivos, %ld bytes\n", a->p[i].info.kind == PK_BEH ? "BP" : "RP", a->p[i].prefix[0] ? a->p[i].prefix : "(raiz)", "", a->p[i].dest, x.files[i], x.bytes[i]);
                for (int i = 0; i < x.outside && i < 3; i++) fprintf(lg, "   fuera: %s\n", x.outEx[i]);
                fclose(lg);
            }
            if (x.outside > 0 && !g_mcaWarn[0])
                snprintf(g_mcaWarn, sizeof(g_mcaWarn), "OJO: %d archivo(s) del zip quedaron fuera de los packs (ej. %.60s)", x.outside, x.outEx[0]);
        }
        total += x.nestedOk;
        if (x.err[0]) snprintf(err, ecap, "%s", x.err);
        else if (er[0]) snprintf(err, ecap, "%s", er);
        else if (total == 0) snprintf(err, ecap, "no se extrajo ningun archivo");
    }
    delete a;
    fclose(f);
    return total;
}

// Ya hay una instalacion previa de este addon? (carpetas <base>_BP / <base>_RP)
static bool mc_addon_there(const McTargets *t, const char *fname) {
    char base[64], p[520];
    mca_base(fname, base, sizeof(base));
    for (int i = 0; i < t->n; i++) {
        snprintf(p, sizeof(p), "%s/behavior_packs/%s_BP", t->path[i], base);
        if (mc_exists(p)) return true;
        snprintf(p, sizeof(p), "%s/resource_packs/%s_RP", t->path[i], base);
        if (mc_exists(p)) return true;
    }
    return false;
}

// Instala el .mcaddon (extrae las carpetas) en todas las carpetas de usuario detectadas.
static void mc_install_addon(const char *src, const char *fname, const McTargets *t, McInstallResult *r, int *packs) {
    r->ok = r->fail = 0;
    r->err[0] = 0;
    g_mcaWarn[0] = 0;
    *packs = 0;
    {  // modo mundo
        char wp[300];
        snprintf(wp, sizeof(wp), "%s/mundo.txt", plat_data_dir());
        FILE *wf = fopen(wp, "rb");
        g_mcWorldMode = wf != NULL;
        g_mcWorldName[0] = 0;
        if (wf) {
            size_t n = fread(g_mcWorldName, 1, sizeof(g_mcWorldName) - 1, wf);
            g_mcWorldName[n] = 0;
            for (char *c = g_mcWorldName; *c; c++) if (*c == '\r' || *c == '\n') { *c = 0; break; }
            fclose(wf);
        }
    }
    if (g_mcWorldMode) {
        char base0[64];
        mca_base(fname, base0, sizeof(base0));
        g_mcDev = false;
        g_mcWorldReg = true;
        static McDirList WL;
        for (int i = 0; i < t->n; i++) {
            char wd[420];
            snprintf(wd, sizeof(wd), "%s/minecraftWorlds", t->path[i]);
            if (!mc_list(wd, &WL)) { r->fail++; if (!r->err[0]) snprintf(r->err, sizeof(r->err), "no veo la carpeta minecraftWorlds"); continue; }
            int done = 0;
            for (int w = 0; w < WL.n; w++) {
                char world[480], ln[520], nm[96] = "";
                snprintf(world, sizeof(world), "%s/%s", wd, WL.names[w]);
                snprintf(ln, sizeof(ln), "%s/levelname.txt", world);
                FILE *lf = fopen(ln, "rb");
                if (!lf) continue;
                size_t m = fread(nm, 1, sizeof(nm) - 1, lf);
                nm[m] = 0;
                fclose(lf);
                for (char *c = nm; *c; c++) if (*c == '\r' || *c == '\n') { *c = 0; break; }
                if (g_mcWorldName[0] && strcmp(nm, g_mcWorldName)) continue;
                char err[200] = "";
                int n = mca_install_zip(src, base0, world, 0, err, sizeof(err));
                if (n > 0) { done++; if (n > *packs) *packs = n; }
                else if (!r->err[0]) snprintf(r->err, sizeof(r->err), "%s", err[0] ? err : "error desconocido");
            }
            if (done > 0) r->ok++;
            else { r->fail++; if (!r->err[0]) snprintf(r->err, sizeof(r->err), "no encontre el mundo \"%.60s\" (revisa /data/mcpatch/mundo.txt)", g_mcWorldName); }
        }
        g_mcWorldReg = false;
        return;
    }
    {
        char dp[300];
        snprintf(dp, sizeof(dp), "%s/dev.txt", plat_data_dir());
        FILE *df = fopen(dp, "rb");
        g_mcDev = df != NULL;
        if (df) fclose(df);
    }
    char base[64];
    mca_base(fname, base, sizeof(base));
    for (int i = 0; i < t->n; i++) {
        char err[200] = "";
        int n = mca_install_zip(src, base, t->path[i], 0, err, sizeof(err));
        if (n > 0) {  // quita el .mcpack/.mcaddon suelto de una instalacion vieja (Minecraft lo muestra como pack roto con una X)
            for (int k = 0; k < 2; k++) {
                char old[520];
                snprintf(old, sizeof(old), "%s/%s/%s", t->path[i], k ? "behavior_packs" : "resource_packs", fname);
                if (mc_exists(old)) remove(old);
            }
        }
        if (n > 0) { r->ok++; if (n > *packs) *packs = n; }
        else {
            r->fail++;
            if (!r->err[0]) snprintf(r->err, sizeof(r->err), "%s", err[0] ? err : "error desconocido");
        }
    }
}
