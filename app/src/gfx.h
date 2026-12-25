// Dibujo 2D mínimo sobre el framebuffer: rectángulos y texto con fuente bitmap 8x16.
#pragma once
#include "i18n.h"
#include "platform.h"
#include "font.h"
#include "font_sdf.h"
#include <string.h>

static uint32_t *FB = 0;

static inline uint32_t RGB(int r, int g, int b) {
    return 0x80000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

// Mezcla a->b, pct = 0..100 de b.
static inline uint32_t mix(uint32_t a, uint32_t b, int pct) {
    int r = (((a >> 16) & 255) * (100 - pct) + ((b >> 16) & 255) * pct) / 100;
    int g = (((a >> 8) & 255) * (100 - pct) + ((b >> 8) & 255) * pct) / 100;
    int bl = ((a & 255) * (100 - pct) + (b & 255) * pct) / 100;
    return RGB(r, g, bl);
}

// Se dibuja en memoria normal (leer la memoria de video de la PS4 es muy lento) y al final se copia.
static uint32_t g_back[(size_t)SCREEN_W * SCREEN_H];
static void gfx_begin() { FB = g_back; }
static void gfx_end() { memcpy(plat_framebuffer(), g_back, sizeof(g_back)); }

static void fill(int x, int y, int w, int h, uint32_t c) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > SCREEN_W) w = SCREEN_W - x;
    if (y + h > SCREEN_H) h = SCREEN_H - y;
    if (w <= 0 || h <= 0) return;
    for (int yy = y; yy < y + h; yy++) {
        uint32_t *row = FB + (size_t)yy * SCREEN_W + x;
        for (int xx = 0; xx < w; xx++) row[xx] = c;
    }
}

// Degradado vertical a (arriba) -> b (abajo).
static void fill_vgrad(int x, int y, int w, int h, uint32_t a, uint32_t b) {
    for (int i = 0; i < h; i++) fill(x, y + i, w, 1, mix(a, b, h > 1 ? i * 100 / (h - 1) : 0));
}

// ---- Texto suave (fuente Inter en campo de distancia, ver font_sdf.h). scale 1 = ~13 px de alto de letra ----
static inline int sdf_idx(unsigned char ch) { return (ch < 32 || ch > 126) ? ('?' - 32) : (ch - 32); }

static inline int text_w(const char *s, int scale) {
    float f = 12.0f * scale / SDF_EM, w = 0;
    for (; *s; s++) w += SDFG[sdf_idx((unsigned char)*s)].adv8 / 8.0f * f;
    return (int)(w + 0.5f);
}

static inline void sdf_blend(int x, int y, uint32_t col, int a256) {
    uint32_t *p = FB + (size_t)y * SCREEN_W + x;
    uint32_t d = *p;
    int r = (int)(((d >> 16) & 255) * (256 - a256) + ((col >> 16) & 255) * a256) >> 8;
    int g = (int)(((d >> 8) & 255) * (256 - a256) + ((col >> 8) & 255) * a256) >> 8;
    int b = (int)((d & 255) * (256 - a256) + (col & 255) * a256) >> 8;
    *p = 0x80000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static void sdf_glyph(float pen, float base, const SdfG &g, float f, uint32_t col) {
    if (!g.w) return;
    float ox = pen + g.bx * f, oy = base + g.by * f;
    int x0 = (int)ox, x1 = (int)(ox + g.w * f) + 1, y0 = (int)oy, y1 = (int)(oy + g.h * f) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > SCREEN_W) x1 = SCREEN_W;
    if (y1 > SCREEN_H) y1 = SCREEN_H;
    const unsigned char *D = SDFD + g.off;
    float k = (float)SDF_SPREAD / 127.0f * f;
    for (int y = y0; y < y1; y++) {
        float v = (y + 0.5f - oy) / f - 0.5f;
        if (v < 0) v = 0;
        if (v > g.h - 1.001f) v = g.h - 1.001f;
        int vi = (int)v;
        float fv = v - vi;
        for (int x = x0; x < x1; x++) {
            float u = (x + 0.5f - ox) / f - 0.5f;
            if (u < 0) u = 0;
            if (u > g.w - 1.001f) u = g.w - 1.001f;
            int ui = (int)u;
            float fu = u - ui;
            const unsigned char *r0 = D + vi * g.w + ui, *r1 = r0 + g.w;
            float d = (r0[0] * (1 - fu) + r0[1] * fu) * (1 - fv) + (r1[0] * (1 - fu) + r1[1] * fu) * fv;
            float a = 0.5f + (d - 128.0f) * k;
            if (a <= 0.f) continue;
            sdf_blend(x, y, col, a >= 1.f ? 256 : (int)(a * 256));
        }
    }
}

// Dibuja texto; si maxChars > 0 recorta con ".." al pasarse.
static void text(int x, int y, const char *s, int scale, uint32_t col, int maxChars = 0) {
    s = tr(s);
    int len = (int)strlen(s);
    bool cut = maxChars > 0 && len > maxChars;
    int n = cut ? maxChars : len;
    float f = 12.0f * scale / SDF_EM, pen = (float)x, base = y + 11.8f * scale;
    for (int i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (cut && i >= n - 2) ch = '.';
        const SdfG &g = SDFG[sdf_idx(ch)];
        sdf_glyph(pen, base, g, f, col);
        pen += g.adv8 / 8.0f * f;
    }
}

// Dibuja una imagen cruda (0x80RRGGBB, w x h) escalada a d x d con vecino mas cercano.
static void blit_scaled(int x, int y, int d, const uint32_t *px, int w, int h) {
    for (int dy = 0; dy < d; dy++) {
        int yy = y + dy;
        if (yy < 0 || yy >= SCREEN_H) continue;
        const uint32_t *src = px + (size_t)(dy * h / d) * w;
        uint32_t *dst = FB + (size_t)yy * SCREEN_W;
        for (int dx = 0; dx < d; dx++) {
            int xx = x + dx;
            if (xx >= 0 && xx < SCREEN_W) dst[xx] = src[dx * w / d];
        }
    }
}

// Imagen cruda w x h escalada a dw x dh (vecino mas cercano).
static void blit_rect(int x, int y, int dw, int dh, const uint32_t *px, int w, int h) {
    for (int dy = 0; dy < dh; dy++) {
        int yy = y + dy;
        if (yy < 0 || yy >= SCREEN_H) continue;
        const uint32_t *src = px + (size_t)(dy * h / dh) * w;
        uint32_t *dst = FB + (size_t)yy * SCREEN_W;
        for (int dx = 0; dx < dw; dx++) {
            int xx = x + dx;
            if (xx >= 0 && xx < SCREEN_W) dst[xx] = src[dx * w / dw];
        }
    }
}
