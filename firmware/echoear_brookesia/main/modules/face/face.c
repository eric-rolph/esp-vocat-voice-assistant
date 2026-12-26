// A live kitten face for a round 360 x 360 screen.
//
// Everything is drawn from shapes, a few rows at a time, with no picture files. Each
// expression is a pose (a set of numbers), and springs move the face between poses.
// Plain C without libraries, so the same file builds for the board and for a browser.
#include "face.h"
#include <string.h>

#ifndef FACE_SCALE
#define FACE_SCALE 1  // the browser preview draws at twice the board's resolution
#endif
#define W FACE_W
#define H FACE_H
#define SUB 2  // sub-rows per row, for smooth edges (2 is visually indistinguishable on 360x360 and halves edge work)
#define PI 3.14159265f
#ifdef __GNUC__
#define FACE_NOINLINE __attribute__((noinline, noclone))
#else
#define FACE_NOINLINE
#endif

typedef struct { float x, y; } pt;

// ---------------------------------------------------------------- small maths

static float fabs_(float v) { return v < 0 ? -v : v; }
static float min_(float a, float b) { return a < b ? a : b; }
static float max_(float a, float b) { return a > b ? a : b; }
static float clamp_(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static float mix_(float a, float b, float t) { return a + (b - a) * t; }
static inline float sqrt_(float v)
{
    if (v <= 0.0f) return 0.0f;
    union { float f; uint32_t u; } x = { v };
    x.u = 0x5f375a86u - (x.u >> 1);
    float y = x.f, h = 0.5f * v;
    y = y * (1.5f - h * y * y);
    y = y * (1.5f - h * y * y);
    return v * y;
}
static float smooth_(float t) { t = clamp_(t, 0, 1); return t * t * (3 - 2 * t); }

static float sin_(float x)
{
    x *= 1.0f / (2 * PI);
    x -= (float)(int)x;
    if (x > 0.5f) x -= 1; else if (x < -0.5f) x += 1;
    float y = 8 * x - 16 * x * fabs_(x);
    return y + 0.225f * (y * fabs_(y) - y);
}
static float cos_(float x) { return sin_(x + PI / 2); }

static uint32_t rng = 0x2545F491;
static float rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return (float)(rng >> 8) / 16777216.0f; }
static float rnd2(float lo, float hi) { return lo + (hi - lo) * rnd(); }

// ---------------------------------------------------------------- shapes

enum { FILL, MASK_SET, MASK_MUL, FILL_MASK };
enum { SOLID, VERTICAL, RADIAL };
enum { POLY, ELLIPSE, RADIAL_OVAL };

typedef struct {
    uint16_t first, count;
    uint8_t op, mask, paint, kind;
    uint32_t c0, c1;
    float gx, gy, gr, gq, inv;      // gradient: centre, radius, height / width, 1 / size
    float ex, ey, eslope, ekx, ec;  // analytical ellipse parameters when kind == ELLIPSE
    int16_t al;                     // alpha, 0 to 256
    float y0, y1;
} shape_t;

#define MAX_PTS 1800
#define MAX_SHAPES 80
FACE_FAR static pt pts[MAX_PTS];
FACE_FAR static float edge_slope[MAX_PTS];  // precomputed dx/dy per polygon edge once per frame
static int npts;
FACE_FAR static shape_t shapes[MAX_SHAPES];  // read once per shape per row; keep internal RAM free for AEC & TLS
static int16_t shape_y0[MAX_SHAPES], shape_y1[MAX_SHAPES];  // SRAM bounds cache avoids PSRAM misses in gather()
static uint8_t shape_is_mask[MAX_SHAPES];
static int nshapes;
static uint16_t across[W];      // how far each column is from the middle (max ~55,834 <= 65,535)
static uint32_t fur[257];  // fur colour by distance from the middle
FACE_FAR static int16_t row_from[H], row_to[H];  // visible horizontal span inside the round screen
FACE_FAR static int32_t row_ky[H];               // precomputed vertical fur-gradient term
FACE_FAR static int16_t fur_in0[H], fur_in1[H];  // inner span where (ky + across[x]) >> 8 < 256
static uint16_t rad_curve[257];         // (t * (512 - t)) >> 8 (0..256) for smooth radial fade

typedef struct { float a, b, c, d, e, f; } mat_t;
static mat_t M;

static void m_reset(void) { M = (mat_t){ FACE_SCALE, 0, 0, FACE_SCALE, 0, 0 }; }
static void m_move(float x, float y) { M.e += M.a * x + M.c * y; M.f += M.b * x + M.d * y; }
static void m_scale(float x, float y) { M.a *= x; M.b *= x; M.c *= y; M.d *= y; }
static void m_turn(float r)
{
    float s = sin_(r), c = cos_(r);
    mat_t o = M;
    M.a = o.a * c + o.c * s; M.b = o.b * c + o.d * s;
    M.c = o.c * c - o.a * s; M.d = o.d * c - o.b * s;
}

static shape_t *cur;
static void begin(void)
{
    if (nshapes >= MAX_SHAPES) nshapes = MAX_SHAPES - 1;
    cur = &shapes[nshapes];
    *cur = (shape_t){ .first = (uint16_t)npts, .al = 256, .y0 = 1e9f, .y1 = -1e9f };
}
static void v(float x, float y)
{
    if (npts >= MAX_PTS) return;
    pt p = { M.a * x + M.c * y + M.e, M.b * x + M.d * y + M.f };
    pts[npts++] = p;
    cur->y0 = min_(cur->y0, p.y);
    cur->y1 = max_(cur->y1, p.y);
}
static shape_t *end(uint32_t color, float alpha, int mask)
{
    cur->count = (uint16_t)(npts - cur->first);
    cur->c0 = cur->c1 = color;
    cur->al = (int16_t)(clamp_(alpha, 0, 1) * 256);
    cur->mask = (uint8_t)mask;
    if (alpha <= 0.004f || (cur->kind == POLY && cur->op != FILL_MASK && cur->count < 3)) {
        npts = cur->first; static shape_t none; none = *cur; return &none;
    }
    nshapes++;
    return cur;
}
static shape_t *fill_mask(uint32_t color, float alpha, int mask, float y0, float y1)
{
    begin();
    cur->op = FILL_MASK;
    cur->y0 = y0; cur->y1 = y1;
    return end(color, alpha, mask);
}
static void vertical(shape_t *s, uint32_t c1, float top, float bottom)
{
    s->paint = VERTICAL; s->c1 = c1;
    s->gy = M.d * top + M.f; s->gr = max_(M.d * (bottom - top), 0.01f);
}
static void radial(shape_t *s, uint32_t c1, float alpha1, float x, float y, float rx, float ry)
{
    (void)alpha1;
    s->paint = RADIAL; s->c1 = c1;
    s->gx = M.a * x + M.c * y + M.e; s->gy = M.b * x + M.d * y + M.f;
    float k = sqrt_(M.a * M.a + M.b * M.b);
    s->gr = max_(rx * k, 0.01f); s->gq = rx / max_(ry, 0.01f);
}
// A radial fade whose boundary is its own ellipse, so no polygon edges are needed.
static void radial_oval(float x, float y, float rx, float ry, uint32_t color, float alpha, int mask)
{
    begin();
    cur->kind = RADIAL_OVAL;
    shape_t *s = end(color, alpha, mask);
    radial(s, color, 0, x, y, rx, ry);
    float ry_px = s->gr / max_(s->gq, 0.01f);
    s->y0 = s->gy - ry_px;
    s->y1 = s->gy + ry_px;
}

static void oval_poly(float x, float y, float rx, float ry, float square, int n)
{
    for (int i = 0; i < n; i++) {
        float t = 2 * PI * i / n, c = cos_(t), s = sin_(t), k = 1 + square * 4 * c * c * s * s;
        v(x + rx * c * k, y + ry * s * k);
    }
}
static void oval(float x, float y, float rx, float ry, float square, int n)
{
    if (square == 0) {
        // Exact affine-transformed ellipse: (cx, cy) + u*cos(t) + v*sin(t)
        float cx = M.a * x + M.c * y + M.e, cy = M.b * x + M.d * y + M.f;
        float ux = M.a * rx, uy = M.b * rx, vx = M.c * ry, vy = M.d * ry;
        float c = uy * uy + vy * vy;
        if (c < 1e-6f) return;
        float ry_eff = sqrt_(c), inv_c = 1.0f / c;
        cur->kind = ELLIPSE;
        cur->ex = cx;
        cur->ey = cy;
        cur->eslope = (ux * uy + vx * vy) * inv_c;          // horizontal centre shift per dy
        cur->ekx = fabs_(ux * vy - uy * vx) * inv_c;        // half-width factor * sqrt(C - dy^2)
        cur->ec = c;                                        // C = ry_eff^2
        cur->y0 = cy - ry_eff;
        cur->y1 = cy + ry_eff;
        return;
    }
    oval_poly(x, y, rx, ry, square, n);
}
static void curve(pt a, pt b, pt c, pt d, int n)  // adds n points, without the last one
{
    for (int i = 0; i < n; i++) {
        float t = (float)i / n, u = 1 - t;
        float p = u * u * u, q = 3 * u * u * t, r = 3 * u * t * t, s = t * t * t;
        v(p * a.x + q * b.x + r * c.x + s * d.x, p * a.y + q * b.y + r * c.y + s * d.y);
    }
}
// A line with round ends, w0 wide at its start, wm in the middle and w1 at its end.
static void stroke(const pt *p, int n, float w0, float wm, float w1)
{
    FACE_FAR static pt nrm[40];
    if (n > 40) n = 40;
    for (int i = 0; i < n; i++) {
        pt a = p[i ? i - 1 : 0], b = p[i < n - 1 ? i + 1 : n - 1];
        float dx = b.x - a.x, dy = b.y - a.y, l = sqrt_(dx * dx + dy * dy);
        if (l < 1e-4f) l = 1e-4f;
        nrm[i] = (pt){ -dy / l, dx / l };
    }
#define WIDTH(i) (0.5f * ((i) * 2 < n - 1 ? mix_(w0, wm, (i) * 2.0f / (n - 1)) : mix_(wm, w1, (i) * 2.0f / (n - 1) - 1)))
    for (int i = 0; i < n; i++) { float w = WIDTH(i); v(p[i].x + nrm[i].x * w, p[i].y + nrm[i].y * w); }
    for (int k = 1; k < 4; k++) {
        float a = PI * k / 4, c = cos_(a), s = sin_(a), w = w1 * 0.5f;
        pt m = nrm[n - 1];
        v(p[n - 1].x + (m.x * c + m.y * s) * w, p[n - 1].y + (m.y * c - m.x * s) * w);
    }
    for (int i = n - 1; i >= 0; i--) { float w = WIDTH(i); v(p[i].x - nrm[i].x * w, p[i].y - nrm[i].y * w); }
    for (int k = 1; k < 4; k++) {
        float a = PI * k / 4, c = cos_(a), s = sin_(a), w = w0 * 0.5f;
        pt m = nrm[0];
        v(p[0].x - (m.x * c + m.y * s) * w, p[0].y - (m.y * c - m.x * s) * w);
    }
}
static void heart(float x, float y, float r)
{
    curve((pt){ x, y + r }, (pt){ x - r * 0.5f, y + r * 0.55f }, (pt){ x - r * 1.12f, y + r * 0.1f }, (pt){ x - r, y - r * 0.38f }, 7);
    curve((pt){ x - r, y - r * 0.38f }, (pt){ x - r * 0.9f, y - r * 0.95f }, (pt){ x - r * 0.18f, y - r * 0.98f }, (pt){ x, y - r * 0.42f }, 7);
    curve((pt){ x, y - r * 0.42f }, (pt){ x + r * 0.18f, y - r * 0.98f }, (pt){ x + r * 0.9f, y - r * 0.95f }, (pt){ x + r, y - r * 0.38f }, 7);
    curve((pt){ x + r, y - r * 0.38f }, (pt){ x + r * 1.12f, y + r * 0.1f }, (pt){ x + r * 0.5f, y + r * 0.55f }, (pt){ x, y + r }, 7);
}
static void star(float x, float y, float r, float inner, int arms, float turn)
{
    for (int i = 0; i < arms * 2; i++) {
        float a = PI * i / arms - PI / 2 + turn, k = i & 1 ? r * inner : r;
        v(x + cos_(a) * k, y + sin_(a) * k);
    }
}
static void drop(float x, float y, float r)
{
    curve((pt){ x, y - r * 1.7f }, (pt){ x + r * 0.35f, y - r * 0.8f }, (pt){ x + r, y - r * 0.4f }, (pt){ x + r, y + r * 0.15f }, 6);
    curve((pt){ x + r, y + r * 0.15f }, (pt){ x + r, y + r * 1.25f }, (pt){ x - r, y + r * 1.25f }, (pt){ x - r, y + r * 0.15f }, 10);
    curve((pt){ x - r, y + r * 0.15f }, (pt){ x - r, y - r * 0.4f }, (pt){ x - r * 0.35f, y - r * 0.8f }, (pt){ x, y - r * 1.7f }, 6);
}

// ---------------------------------------------------------------- looks

typedef struct {
    uint32_t mid, edge, muzzle, stripe, liner, white, white1, iris0, iris1, glow, pupil, nose, nose1, blush, line, whisker, chalk, spark;
    float muzzle_a, stripe_a;
} coat_t;

static const coat_t coats[FACE_COATS] = {
    // Apricot
    { 0xFFC68A, 0xF7924A, 0xFFF1DC, 0xE07A33, 0x3B1D1A, 0xFFFFFF, 0xDCE6F2, 0x0B4B52, 0x37D6B4, 0xB8FFE0, 0x0A1F26,
      0xFF7F8E, 0xE4566E, 0xFF5E62, 0x5A2A22, 0xFFF6E8, 0xFFFFFF, 0xFFF3A6, 0.95f, 0.75f },
    // Midnight
    { 0x5563B4, 0x1C2458, 0x8E9BDD, 0x7886D6, 0x0A0D28, 0xF4FAFF, 0xB9C9F0, 0x6A2A00, 0xFFB52E, 0xFFF0A0, 0x140A12,
      0xFF8FA8, 0xD9597C, 0xFF5D8F, 0x0A0D28, 0xC9D3FF, 0xFFFFFF, 0xFFF3A6, 0.75f, 0.70f },
    // Blossom
    { 0xFFF3F4, 0xF6B9CB, 0xFFFFFF, 0xEE9DB8, 0x4A2140, 0xFFFFFF, 0xE2DDF3, 0x35247C, 0x8C8BFF, 0xDCD6FF, 0x1B1033,
      0xFF8AA5, 0xE85F86, 0xFF6F9C, 0x6A2C4D, 0xE7A3BB, 0xD0487F, 0xFFB52E, 0.90f, 0.70f },
    // Snow
    { 0xFFFFFF, 0xDDE9F7, 0xFFFFFF, 0xB8CFE8, 0x1E2A42, 0xFFFFFF, 0xE0EAF6, 0x0C4A7A, 0x4DD2FF, 0xD6F6FF, 0x0B1F33,
      0xFF8FA8, 0xE06080, 0xFF7B9C, 0x2A3A54, 0xB8CFE8, 0xFFFFFF, 0xFFE680, 0.85f, 0.65f },
    // Mint
    { 0xD4F8E8, 0x7EDAB8, 0xF3FFF9, 0x4FB894, 0x16332B, 0xFFFFFF, 0xD8F2E8, 0x8A3B00, 0xFFC13B, 0xFFF2B2, 0x1F180D,
      0xFF8878, 0xDF5C52, 0xFF7C70, 0x1E4237, 0xE9FFF6, 0xFFFFFF, 0xFFF2A0, 0.88f, 0.68f },
    // Rainbow (animated radial spectrum fur built in face_prepare())
    { 0xFFE6FA, 0x7BDFF2, 0xFFF9F4, 0x9B5DE5, 0x22184C, 0xFFFFFF, 0xE6E4FF, 0x4C1D95, 0x22D3EE, 0xE0F2FE, 0x140E2D,
      0xFF6FA9, 0xE14887, 0xFF7AB6, 0x311B63, 0xFFFFFF, 0xFFFFFF, 0xFFF3A6, 0.80f, 0.58f },
};

// Flash/I-cache HSV->RGB888 helper for animated Rainbow coat & hero suit (zero IRAM growth).
static uint32_t hsv_rgb(float h, float s, float v)
{
    h -= (float)(int)h;
    if (h < 0.0f) h += 1.0f;
    float hf = h * 6.0f;
    int sector = (int)hf;
    float f = hf - (float)sector;
    float p = v * (1.0f - s);
    float q = v * (1.0f - s * f);
    float t = v * (1.0f - s * (1.0f - f));
    float rf = v, gf = t, bf = p;
    switch (sector) {
    case 0: rf = v; gf = t; bf = p; break;
    case 1: rf = q; gf = v; bf = p; break;
    case 2: rf = p; gf = v; bf = t; break;
    case 3: rf = p; gf = q; bf = v; break;
    case 4: rf = t; gf = p; bf = v; break;
    default: rf = v; gf = p; bf = q; break;
    }
    uint32_t r = (uint32_t)(clamp_(rf, 0.0f, 1.0f) * 255.0f);
    uint32_t g = (uint32_t)(clamp_(gf, 0.0f, 1.0f) * 255.0f);
    uint32_t b = (uint32_t)(clamp_(bf, 0.0f, 1.0f) * 255.0f);
    return (r << 16) | (g << 8) | b;
}

// ---------------------------------------------------------------- poses

typedef struct {
    float lidL, lidR;      // upper lids: 0 open, 1 closed
    float lowL, lowR;      // lower lids: 0 down, 1 up
    float arc;             // closed-eye curve: above 0 smiling, below 0 sleeping
    float slant;           // above 0 cross, below 0 worried
    float eye, pupil;      // sizes
    float gx, gy;          // where it looks, -1 to 1
    float browY, browA, browL, browR, brow;  // height, angle, extra height per side, strength
    float mw, mo, ms, mr, mx;  // mouth: half width, opening, smile, roundness, sideways
    float tongue, fang;
    float blush, tear, shine;
    float roll, x, y, squash;  // head
    float heart, star, spiral; // eye pictures
    float whisk;
} pose_t;
#define NPARAM ((int)(sizeof(pose_t) / sizeof(float)))

static const pose_t REST = { .eye = 1, .pupil = 1, .arc = -0.25f, .brow = 0.55f, .mw = 25, .ms = 0.45f, .blush = 0.30f, .fang = 1, .shine = 0.2f };

static pose_t pose_for(int e)
{
    pose_t p = REST;
    switch (e) {
    case FACE_HAPPY:     p.lowL = p.lowR = 0.40f; p.arc = 0.75f; p.ms = 1; p.mw = 29; p.mo = 12; p.blush = 0.7f; p.browY = -7; break;
    case FACE_GIGGLING:  p.lidL = p.lidR = p.lowL = p.lowR = 1; p.arc = 0.85f; p.ms = 1; p.mw = 32; p.mo = 25; p.blush = 0.95f; p.browY = -9; break;
    case FACE_LOVING:    p.eye = 1.08f; p.heart = 1; p.ms = 1; p.mw = 28; p.mo = 9; p.blush = 1; p.browY = -9; p.browA = -0.15f; break;
    case FACE_SHY:       p.lidL = p.lidR = 0.30f; p.lowL = p.lowR = 0.15f; p.gx = -0.75f; p.gy = 0.55f; p.ms = 0.5f; p.mw = 17; p.blush = 1.25f; p.roll = -0.10f; p.browA = -0.35f; p.brow = 0.8f; p.y = 4; p.pupil = 1.08f; break;
    case FACE_EXCITED:   p.eye = 1.14f; p.star = 1; p.ms = 1; p.mw = 32; p.mo = 24; p.blush = 0.8f; p.browY = -14; break;
    case FACE_PROUD:     p.lidL = p.lidR = p.lowL = p.lowR = 1; p.arc = 0.30f; p.ms = 1.1f; p.mw = 30; p.blush = 0.6f; p.y = -8; p.browY = -8; p.browA = 0.12f; break;
    case FACE_SMUG:      p.lidL = p.lidR = 0.46f; p.lowL = p.lowR = 0.20f; p.arc = 0.1f; p.gx = 0.55f; p.gy = 0.05f; p.ms = 1; p.mw = 26; p.mx = 5; p.browL = 3; p.browR = -12; p.brow = 0.95f; p.roll = 0.05f; break;
    case FACE_WINKING:   p.lidR = p.lowR = 1; p.arc = 0.75f; p.lowL = 0.12f; p.ms = 1.1f; p.mw = 29; p.mo = 7; p.blush = 0.7f; p.roll = 0.09f; p.browL = -9; p.browR = 3; break;
    case FACE_SILLY:     p.lidL = p.lowL = 1; p.arc = 0.75f; p.eye = 1.05f; p.ms = 1; p.mw = 27; p.tongue = 1.15f; p.blush = 0.7f; p.roll = -0.12f; p.browR = -12; break;
    case FACE_YUMMY:     p.lidL = p.lidR = p.lowL = p.lowR = 1; p.arc = 0.6f; p.ms = 1; p.mw = 29; p.tongue = 0.62f; p.mx = 6; p.blush = 0.9f; break;
    case FACE_SURPRISED: p.eye = 1.17f; p.pupil = 0.74f; p.browY = -20; p.brow = 0.8f; p.ms = 0; p.mw = 15; p.mo = 27; p.mr = 1; p.fang = 0; p.y = -5; p.whisk = -1; break;
    case FACE_CURIOUS:   p.eye = 1.10f; p.pupil = 1.16f; p.browL = -11; p.browR = 2; p.brow = 0.85f; p.roll = 0.14f; p.mw = 17; p.ms = 0.4f; p.gy = -0.15f; break;
    case FACE_THINKING:  p.lidL = 0.12f; p.lidR = 0.30f; p.lowL = p.lowR = 0.12f; p.gx = 0.72f; p.gy = -0.85f; p.browL = -9; p.browR = 5; p.brow = 0.9f; p.mw = 13; p.ms = 0.05f; p.mx = -7; p.roll = -0.06f; break;
    case FACE_CONFUSED:  p.lidL = 0.34f; p.browL = 0; p.browR = -13; p.brow = 0.95f; p.browA = -0.08f; p.mw = 18; p.ms = -0.45f; p.mx = 5; p.roll = 0.12f; p.gx = -0.2f; break;
    case FACE_DIZZY:     p.eye = 1.05f; p.spiral = 1; p.browA = -0.35f; p.brow = 0.8f; p.mw = 21; p.mo = 13; p.ms = -0.3f; break;
    case FACE_SLEEPY:    p.lidL = 0.60f; p.lidR = 0.68f; p.lowL = p.lowR = 0.06f; p.gy = 0.45f; p.mw = 17; p.ms = 0.15f; p.browY = 4; p.y = 5; p.roll = 0.05f; break;
    case FACE_ASLEEP:    p.lidL = p.lidR = 1; p.lowL = p.lowR = 1; p.arc = -0.55f; p.mw = 15; p.ms = 0.35f; p.y = 9; p.roll = 0.09f; p.brow = 0.35f; p.blush = 0.5f; break;
    case FACE_SAD:       p.lidL = p.lidR = 0.16f; p.slant = -0.95f; p.eye = 1.05f; p.pupil = 1.14f; p.gy = 0.45f; p.browA = -0.62f; p.brow = 1; p.browY = -3; p.mw = 19; p.ms = -1; p.y = 6; p.shine = 1; p.tear = 0.35f; p.whisk = 1; break;
    case FACE_CRYING:    p.lidL = p.lidR = 0.30f; p.lowL = p.lowR = 0.18f; p.slant = -1.1f; p.pupil = 1.1f; p.browA = -0.75f; p.brow = 1; p.mw = 22; p.mo = 19; p.ms = -1.1f; p.shine = 1; p.tear = 1; p.blush = 0.9f; p.y = 6; p.whisk = 1; break;
    case FACE_WORRIED:   p.slant = -0.55f; p.eye = 1.06f; p.pupil = 0.84f; p.browA = -0.55f; p.brow = 1; p.browY = -6; p.mw = 19; p.ms = -0.55f; p.shine = 0.7f; p.gx = -0.25f; break;
    case FACE_GRUMPY:    p.lidL = p.lidR = 0.30f; p.lowL = p.lowR = 0.16f; p.slant = 1.15f; p.pupil = 0.92f; p.browA = 0.62f; p.brow = 1; p.browY = 5; p.mw = 19; p.ms = -0.95f; p.blush = 0.9f; p.whisk = -0.6f; break;
    case FACE_LISTENING: p.eye = 1.09f; p.pupil = 1.12f; p.browY = -8; p.mw = 20; p.ms = 0.65f; p.roll = 0.07f; p.gy = -0.08f; break;
    case FACE_YAWNING:   p.lidL = p.lidR = p.lowL = p.lowR = 1; p.arc = 0.35f; p.mw = 24; p.mo = 46; p.mr = 0.85f; p.ms = 0; p.browY = -12; p.browA = -0.2f; p.y = -6; p.tear = 0.3f; break;
    default: break;
    }
    return p;
}

// ---------------------------------------------------------------- state

typedef struct { uint8_t kind; float x, y, vx, vy, age, life, size, rot, vr; } bit_t;
enum { B_NONE, B_HEART, B_STAR, B_ZED, B_NOTE, B_TEAR, B_ASK, B_BANG };
#define MAX_BITS 14

typedef struct {
    float x, y, z, vx, vy, vz, grav, rest;
    float tx, ty;         // resting screen position (logical 360x360)
    float q[4];           // orientation quaternion (w, x, y, z)
    float q_land[4];      // exact camera-facing rest quaternion for Face 0
    float wx, wy, wz;     // angular velocity (rad/s)
    float wobble_amp, wobble_axis;
    float squash;
    uint32_t scramble;
    int value, bounces;
    uint8_t settled;
} die_body_t;

typedef struct {
    uint8_t active, two_dice, is_coin, is_percentile, crit_high, crit_low, crit_burst;
    uint8_t shape_kind;   // 0=coin, 1=d4, 2=d6, 3=d8, 4=d10, 5=d12, 6=d20
    int sides, count;
    float t, roll_dur, hold_dur, fade_dur;
    uint32_t seed, rng;
    die_body_t body[2];
} dice_state_t;

static struct {
    pose_t now, vel;
    int expr, coat, costume, costume_color;
    float t, since;             // seconds since the start and since the last change
    float blink, blink_in;      // blink progress and time to the next one
    float look_in, lookx, looky;
    float talk, shape, talk_s, shape_s;   // loudness and mouth shape of the voice
    float speak;                          // 1 while it speaks, and through short pauses
    float hear, hear_s;                   // loudness of the person talking
    float fx, fy; int follow;             // finger or face to follow
    float pet, poke, bit_in;
    float timer_prog;
    uint32_t timer_rem_sec;
    int timer_urgent;
    int connecting;
    float toast_t, toast_dur, toast_prog;
    uint32_t toast_rgb;
    uint8_t toast_rainbow, ambient;
    int prev_coat;
    float coat_blend;
    char badge[10];
    uint32_t badge_rgb;
    float badge_t, badge_dur;
    int clock_h, clock_m;
    uint8_t clock_show;
    float clock_peek_t, clock_peek_dur;
    float firefly_in, firefly_t, firefly_life;
    dice_state_t dice;
    bit_t bits[MAX_BITS];
} S;
static uint8_t rim_active;
static uint8_t caches_dirty = 1;

static void add_bit(int kind, float x, float y, float vx, float vy, float life, float size, float vr)
{
    for (int i = 0; i < MAX_BITS; i++) {
        if (S.bits[i].kind) continue;
        S.bits[i] = (bit_t){ (uint8_t)kind, x, y, vx, vy, 0, life, size, rnd2(-0.25f, 0.25f), vr };
        return;
    }
}

void face_init(uint32_t seed)
{
    rng = seed | 1;
    int coat = S.coat;
    int costume = S.costume;
    int costume_color = S.costume_color;
    __builtin_memset(&S, 0, sizeof S);
    S.coat = coat;
    S.prev_coat = coat;
    S.coat_blend = 1.0f;
    S.costume = costume;
    S.costume_color = costume_color;
    S.now = pose_for(FACE_NEUTRAL);
    S.blink_in = 1.2f;
    S.look_in = 1.5f;
    S.firefly_in = 8.0f;
    caches_dirty = 1;
}
void face_expression(int e)
{
    if (e < 0 || e >= FACE_EXPRESSIONS || e == S.expr) return;
    int was = S.expr;
    S.expr = e;
    S.since = 0;
    S.bit_in = 0.15f;
    // A quick blink hides the swap between eye pictures, as in hand-drawn animation.
    if (e == FACE_LOVING || e == FACE_EXCITED || e == FACE_DIZZY || was == FACE_LOVING || was == FACE_EXCITED || was == FACE_DIZZY) S.blink = 0.001f;
    if (e == FACE_SURPRISED) { S.vel.y = -150; S.vel.squash = 1.2f; add_bit(B_BANG, 292, 92, 0, -8, 0.9f, 15, 0); }
    if (e == FACE_CURIOUS || e == FACE_CONFUSED) add_bit(B_ASK, 292, 88, 0, -9, 1.5f, 15, 0);
    if (e == FACE_EXCITED || e == FACE_HAPPY || e == FACE_GIGGLING) S.vel.squash = -0.9f;
}
int face_current(void) { return S.expr; }
void face_coat(int c)
{
    if (c < 0 || c >= FACE_COATS || c == S.coat) return;
    if (S.t > 0.05f) {
        S.prev_coat = S.coat;
        S.coat_blend = 0.0f;
    } else {
        S.prev_coat = c;
        S.coat_blend = 1.0f;
    }
    S.coat = c;
}
void face_costume(int costume)
{
    const int next = costume ? 1 : 0;
    if (next == S.costume) return;
    S.costume = next;
    S.vel.squash = next ? -1.4f : 0.8f;
    S.vel.y = next ? -70.0f : 30.0f;
    S.blink = 0.001f;
    if (next) {
        for (int i = 0; i < 10; i++) {
            float a = (2.0f * PI * i) / 10.0f - PI * 0.5f;
            float sp = (i & 1) ? 46.0f : 38.0f;
            add_bit(B_STAR, 180.0f + cos_(a) * 112.0f, 168.0f + sin_(a) * 86.0f,
                    cos_(a) * sp, sin_(a) * (sp * 0.82f), 0.95f, (i & 1) ? 14.0f : 11.0f, (i & 1) ? 2.6f : -2.4f);
        }
    }
}
int face_get_costume(void) { return S.costume; }
void face_costume_color(int color)
{
    const int clamped = (color >= 0 && color < FACE_COSTUME_COLORS) ? color : 0;
    if (clamped == S.costume_color) return;
    S.costume_color = clamped;
    if (S.costume) {
        S.vel.squash = -0.9f;
        for (int i = 0; i < 4; i++) {
            float a = (2.0f * PI * i) / 4.0f + 0.4f;
            add_bit(B_STAR, 180.0f + cos_(a) * 108.0f, 168.0f + sin_(a) * 80.0f,
                    cos_(a) * 34.0f, sin_(a) * 28.0f, 0.7f, 11.0f, (i & 1) ? 2.2f : -2.2f);
        }
    }
}
int face_get_costume_color(void) { return S.costume_color; }
void face_talk(float level, float shape) { S.talk = clamp_(level, 0, 1); S.shape = clamp_(shape, 0, 1); }
void face_hear(float level) { S.hear = clamp_(level, 0, 1); }
void face_look(float x, float y, int on) { S.fx = clamp_(x, -1, 1); S.fy = clamp_(y, -1, 1); S.follow = on; }
void face_pet(float amount) { S.pet = min_(S.pet + amount, 1.6f); }
void face_poke(void) { S.poke = 1; S.vel.squash = 1.9f; S.vel.y = 40; }
void face_timer(float progress, int urgent)
{
    S.timer_prog = clamp_(progress, 0.0f, 1.0f);
    if (S.timer_prog <= 0.001f) S.timer_rem_sec = 0;
    S.timer_urgent = urgent ? 1 : 0;
}
void face_timer_detail(float progress, uint32_t remaining_sec, int urgent)
{
    S.timer_prog = clamp_(progress, 0.0f, 1.0f);
    S.timer_rem_sec = S.timer_prog > 0.001f ? remaining_sec : 0U;
    S.timer_urgent = urgent ? 1 : 0;
}
void face_clock_peek(float duration_sec)
{
    S.clock_peek_dur = max_(duration_sec, 0.5f);
    S.clock_peek_t = S.clock_peek_dur;
}
void face_status(int connecting)
{
    S.connecting = connecting ? 1 : 0;
}
void face_toast(uint32_t rgb, float progress, float duration_sec, int rainbow)
{
    S.toast_rgb = rgb;
    S.toast_prog = clamp_(progress, 0.0f, 1.0f);
    S.toast_dur = max_(duration_sec, 0.1f);
    S.toast_t = S.toast_dur;
    S.toast_rainbow = rainbow ? 1 : 0;
}
void face_ambient(int mode)
{
    S.ambient = (mode >= 0 && mode <= 2) ? (uint8_t)mode : 0;
}
int face_get_ambient(void)
{
    return (int)S.ambient;
}
void face_badge(const char *text, uint32_t accent_rgb, float duration_sec)
{
    if (!text) {
        S.badge_t = 0.0f;
        S.badge[0] = '\0';
        return;
    }
    int n = 0;
    while (text[n] && n < 8) {
        char ch = text[n];
        if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
        const int ok = (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                       ch == ':' || ch == '-' || ch == '+' || ch == '%' || ch == '!' || ch == ' ';
        S.badge[n++] = ok ? ch : ' ';
    }
    S.badge[n] = '\0';
    S.badge_rgb = accent_rgb;
    S.badge_dur = max_(duration_sec, 0.2f);
    S.badge_t = n > 0 ? S.badge_dur : 0.0f;
}
void face_clock(int hour24, int minute, int show)
{
    S.clock_h = hour24 < 0 ? 0 : (hour24 > 23 ? 23 : hour24);
    S.clock_m = minute < 0 ? 0 : (minute > 59 ? 59 : minute);
    S.clock_show = show ? 1 : 0;
}

static uint32_t dice_xorshift(uint32_t *st)
{
    uint32_t x = (*st) | 1u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *st = x;
    return x;
}
static float dice_frnd(uint32_t *st, float lo, float hi)
{
    return lo + (hi - lo) * ((float)(dice_xorshift(st) >> 8) * (1.0f / 16777216.0f));
}
static void q_norm(float q[4])
{
    float l2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    if (l2 < 1e-8f) { q[0] = 1.0f; q[1] = q[2] = q[3] = 0.0f; return; }
    float inv = 1.0f / sqrt_(l2);
    q[0] *= inv; q[1] *= inv; q[2] *= inv; q[3] *= inv;
}
static void q_mul(const float a[4], const float b[4], float out[4])
{
    out[0] = a[0] * b[0] - a[1] * b[1] - a[2] * b[2] - a[3] * b[3];
    out[1] = a[0] * b[1] + a[1] * b[0] + a[2] * b[3] - a[3] * b[2];
    out[2] = a[0] * b[2] - a[1] * b[3] + a[2] * b[0] + a[3] * b[1];
    out[3] = a[0] * b[3] + a[1] * b[2] - a[2] * b[1] + a[3] * b[0];
}
static void q_from_mat(const float r[9], float q[4])
{
    // r is row-major 3x3 rotation matrix
    float tr = r[0] + r[4] + r[8];
    if (tr > 0.0f) {
        float s = sqrt_(tr + 1.0f) * 2.0f;
        q[0] = 0.25f * s;
        q[1] = (r[7] - r[5]) / s;
        q[2] = (r[2] - r[6]) / s;
        q[3] = (r[3] - r[1]) / s;
    } else if (r[0] > r[4] && r[0] > r[8]) {
        float s = sqrt_(1.0f + r[0] - r[4] - r[8]) * 2.0f;
        q[0] = (r[7] - r[5]) / s;
        q[1] = 0.25f * s;
        q[2] = (r[1] + r[3]) / s;
        q[3] = (r[2] + r[6]) / s;
    } else if (r[4] > r[8]) {
        float s = sqrt_(1.0f + r[4] - r[0] - r[8]) * 2.0f;
        q[0] = (r[2] - r[6]) / s;
        q[1] = (r[1] + r[3]) / s;
        q[2] = 0.25f * s;
        q[3] = (r[5] + r[7]) / s;
    } else {
        float s = sqrt_(1.0f + r[8] - r[0] - r[4]) * 2.0f;
        q[0] = (r[3] - r[1]) / s;
        q[1] = (r[2] + r[6]) / s;
        q[2] = (r[5] + r[7]) / s;
        q[3] = 0.25f * s;
    }
    q_norm(q);
}
static void q_to_mat(const float q[4], float r[9])
{
    float w = q[0], x = q[1], y = q[2], z = q[3];
    float xx = x * x, yy = y * y, zz = z * z;
    float xy = x * y, xz = x * z, yz = y * z;
    float wx = w * x, wy = w * y, wz = w * z;
    r[0] = 1.0f - 2.0f * (yy + zz); r[1] = 2.0f * (xy - wz);        r[2] = 2.0f * (xz + wy);
    r[3] = 2.0f * (xy + wz);        r[4] = 1.0f - 2.0f * (xx + zz); r[5] = 2.0f * (yz - wx);
    r[6] = 2.0f * (xz - wy);        r[7] = 2.0f * (yz + wx);        r[8] = 1.0f - 2.0f * (xx + yy);
}
static void q_nlerp(const float a[4], const float b[4], float t, float out[4])
{
    float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
    float sign = dot < 0.0f ? -1.0f : 1.0f;
    for (int i = 0; i < 4; i++) out[i] = a[i] + (b[i] * sign - a[i]) * t;
    q_norm(out);
}
static void q_step(float q[4], float wx, float wy, float wz, float dt)
{
    float dq[4] = {
        0.5f * (-q[1] * wx - q[2] * wy - q[3] * wz) * dt,
        0.5f * ( q[0] * wx + q[2] * wz - q[3] * wy) * dt,
        0.5f * ( q[0] * wy - q[1] * wz + q[3] * wx) * dt,
        0.5f * ( q[0] * wz + q[1] * wy - q[2] * wx) * dt,
    };
    for (int i = 0; i < 4; i++) q[i] += dq[i];
    q_norm(q);
}

static void dice_compute_land_quat(uint8_t shape_kind, float out_q[4]);

void FACE_NOINLINE face_roll_dice(int sides, int result, int secondary, int count, int flags, uint32_t seed)
{
    dice_state_t *d = &S.dice;
    __builtin_memset(d, 0, sizeof(*d));
    d->active = 1;
    d->two_dice = (flags & 1) ? 1 : 0;
    d->is_coin = (flags & 2) ? 1 : 0;
    d->is_percentile = (flags & 4) ? 1 : 0;
    d->crit_high = (flags & 8) ? 1 : 0;
    d->crit_low = (flags & 16) ? 1 : 0;
    d->sides = sides;
    d->count = count > 0 ? count : 1;
    d->seed = seed ? seed : (rng ^ 0x9E3779B9u);
    d->rng = d->seed | 1u;

    if (d->is_coin) d->shape_kind = 0;
    else if (d->is_percentile) { d->shape_kind = 4; d->two_dice = 1; }
    else if (sides <= 4) d->shape_kind = 1;
    else if (sides == 6) d->shape_kind = 2;
    else if (sides == 8) d->shape_kind = 3;
    else if (sides == 10) d->shape_kind = 4;
    else if (sides == 12) d->shape_kind = 5;
    else d->shape_kind = 6;

    d->roll_dur = dice_frnd(&d->rng, 1.28f, 1.82f);
    d->hold_dur = 2.95f;
    d->fade_dur = 0.55f;

    const float pair_tilt = dice_frnd(&d->rng, -0.18f, 0.18f);
    const float pair_sep = 60.0f;
    for (int i = 0; i < 2; i++) {
        die_body_t *b = &d->body[i];
        b->value = (i == 0) ? result : secondary;
        b->scramble = dice_xorshift(&d->rng);
        if (d->two_dice) {
            float sign = (i == 0) ? -1.0f : 1.0f;
            b->tx = 180.0f + sign * pair_sep * cos_(pair_tilt);
            b->ty = 162.0f + sign * pair_sep * sin_(pair_tilt) + dice_frnd(&d->rng, -8.0f, 8.0f);
        } else {
            b->tx = 180.0f + dice_frnd(&d->rng, -22.0f, 22.0f);
            b->ty = 158.0f + dice_frnd(&d->rng, -16.0f, 18.0f);
        }
        float entry_ang = dice_frnd(&d->rng, 0.0f, 2.0f * PI);
        if (d->two_dice) {
            entry_ang = (i == 0 ? PI : 0.0f) + dice_frnd(&d->rng, -0.85f, 0.85f);
        }
        float entry_r = dice_frnd(&d->rng, 122.0f, 148.0f);
        b->x = 180.0f + cos_(entry_ang) * entry_r;
        b->y = 168.0f + sin_(entry_ang) * entry_r;
        b->z = dice_frnd(&d->rng, 22.0f, 44.0f);
        float flight = max_(0.55f, d->roll_dur * 0.72f);
        b->vx = (b->tx - b->x) / flight + dice_frnd(&d->rng, -45.0f, 45.0f);
        b->vy = (b->ty - b->y) / flight + dice_frnd(&d->rng, -45.0f, 45.0f);
        b->vz = dice_frnd(&d->rng, 185.0f, 290.0f);
        b->grav = dice_frnd(&d->rng, 760.0f, 900.0f);
        b->rest = dice_frnd(&d->rng, 0.44f, 0.64f);
        b->q[0] = dice_frnd(&d->rng, -1.0f, 1.0f);
        b->q[1] = dice_frnd(&d->rng, -1.0f, 1.0f);
        b->q[2] = dice_frnd(&d->rng, -1.0f, 1.0f);
        b->q[3] = dice_frnd(&d->rng, -1.0f, 1.0f);
        q_norm(b->q);
        dice_compute_land_quat(d->shape_kind, b->q_land);
        b->wx = dice_frnd(&d->rng, 6.0f, 12.0f) * ((dice_xorshift(&d->rng) & 1u) ? 1.0f : -1.0f);
        b->wy = dice_frnd(&d->rng, 6.0f, 12.0f) * ((dice_xorshift(&d->rng) & 1u) ? 1.0f : -1.0f);
        b->wz = dice_frnd(&d->rng, 4.0f, 9.5f) * ((dice_xorshift(&d->rng) & 1u) ? 1.0f : -1.0f);
        if ((dice_xorshift(&d->rng) % 100u) < 38u) {
            b->wobble_amp = dice_frnd(&d->rng, 0.22f, 0.40f);
            b->wobble_axis = dice_frnd(&d->rng, 0.0f, PI);
        } else {
            b->wobble_amp = 0.0f;
        }
    }
    S.vel.squash = -0.65f;
}

// Clockwise turn angle in [0, 1) starting at 12 o'clock, plain C (<0.15 deg error).
static inline float rim_oct(float z) { return 0.125f * z + 0.0435f * z * (1.0f - z); }
static inline float rim_turn(float dx, float dy)
{
    float ax = fabs_(dx), ay = fabs_(dy);
    if (ax == 0.0f && ay == 0.0f) return 0.0f;
    if (dx >= 0.0f) {
        if (dy < 0.0f) return ax <= ay ? rim_oct(ax / ay) : 0.25f - rim_oct(ay / ax);
        return ay <= ax ? 0.25f + rim_oct(ay / ax) : 0.50f - rim_oct(ax / ay);
    }
    if (dy >= 0.0f) return ax <= ay ? 0.50f + rim_oct(ax / ay) : 0.75f - rim_oct(ay / ax);
    return ay <= ax ? 0.75f + rim_oct(ay / ax) : 1.00f - rim_oct(ax / ay);
}

// ---------------------------------------------------------------- movement

static void spring(float *x, float *vel, float target, float w, float z, float dt)
{
    *vel += (w * w * (target - *x) - 2 * z * w * *vel) * dt;
    *x += *vel * dt;
}

void face_step(float dt)
{
    dt = clamp_(dt, 0, 0.1f);
    S.t += dt;
    // Wrap elapsed animation clock every 12 h to prevent float32 trig precision loss over multi-day uptime.
    if (S.t > 43200.0f) S.t -= 43200.0f;
    S.since += dt;
    if (S.toast_t > 0.0f) {
        S.toast_t = max_(0.0f, S.toast_t - dt);
    }
    if (S.badge_t > 0.0f) {
        S.badge_t = max_(0.0f, S.badge_t - dt);
    }
    if (S.clock_peek_t > 0.0f) {
        S.clock_peek_t = max_(0.0f, S.clock_peek_t - dt);
    }
    if (S.coat_blend < 1.0f) {
        S.coat_blend = min_(1.0f, S.coat_blend + dt * (1.0f / 0.45f));
    }
    // Step 3D unpredictable dice physics (Flash-only via inline updates on S.dice).
    if (S.dice.active) {
        dice_state_t *d = &S.dice;
        d->t += dt;
        const float total_dur = d->roll_dur + d->hold_dur + d->fade_dur;
        if (d->t >= total_dur) {
            d->active = 0;
        } else {
            const int nd = d->two_dice ? 2 : 1;
            const float align_start = max_(0.25f, d->roll_dur - 0.40f);
            for (int i = 0; i < nd; i++) {
                die_body_t *b = &d->body[i];
                b->squash = max_(0.0f, b->squash - dt * 5.0f);
                if (d->t < d->roll_dur) {
                    b->x += b->vx * dt;
                    b->y += b->vy * dt;
                    b->vz -= b->grav * dt;
                    b->z += b->vz * dt;
                    // Gentle homing pull toward resting spot during final tumble.
                    float pull = (d->t > align_start * 0.55f) ? 4.8f : 1.1f;
                    b->vx += (b->tx - b->x) * pull * dt;
                    b->vy += (b->ty - b->y) * pull * dt;
                    float damp = 1.0f - min_(0.95f, dt * 2.4f);
                    b->vx *= damp;
                    b->vy *= damp;
                    // Soft circular bezel ricochet keeps tumbling dice framed on the round LCD.
                    float rdx = b->x - 180.0f, rdy = b->y - 168.0f;
                    float r2 = rdx * rdx + rdy * rdy;
                    if (r2 > 105.0f * 105.0f) {
                        float r = sqrt_(r2);
                        float nx = rdx / r, ny = rdy / r;
                        b->x = 180.0f + nx * 105.0f;
                        b->y = 168.0f + ny * 105.0f;
                        float vn = b->vx * nx + b->vy * ny;
                        if (vn > 0.0f) {
                            b->vx -= 1.65f * vn * nx;
                            b->vy -= 1.65f * vn * ny;
                        }
                    }
                    // Tabletop bounce with randomized torque kick and face scramble!
                    if (b->z <= 0.0f && b->vz < 0.0f) {
                        b->z = 0.0f;
                        b->vz = -b->vz * b->rest;
                        if (b->vz < 34.0f) b->vz = 0.0f;
                        b->bounces++;
                        b->squash = 0.22f;
                        b->wx += dice_frnd(&d->rng, -5.5f, 5.5f);
                        b->wy += dice_frnd(&d->rng, -5.5f, 5.5f);
                        b->wz += dice_frnd(&d->rng, -4.0f, 4.0f);
                        b->scramble = dice_xorshift(&d->rng);
                    }
                    float spin_damp = 1.0f - min_(0.95f, dt * (d->t > align_start ? 6.5f : 0.65f));
                    b->wx *= spin_damp; b->wy *= spin_damp; b->wz *= spin_damp;
                    q_step(b->q, b->wx, b->wy, b->wz, dt);
                    if (d->t > align_start) {
                        float u = smooth_((d->t - align_start) / max_(0.05f, d->roll_dur - align_start));
                        q_nlerp(b->q, b->q_land, min_(1.0f, u * 0.35f + (u > 0.92f ? 0.65f : 0.0f)), b->q);
                    }
                } else {
                    b->x = mix_(b->x, b->tx, min_(1.0f, dt * 12.0f));
                    b->y = mix_(b->y, b->ty, min_(1.0f, dt * 12.0f));
                    b->z = mix_(b->z, 0.0f, min_(1.0f, dt * 14.0f));
                    b->settled = 1;
                    float wt = d->t - d->roll_dur;
                    if (b->wobble_amp > 0.005f && wt < 0.48f) {
                        float env = (1.0f - wt * (1.0f / 0.48f));
                        float ang = sin_(wt * 26.0f) * b->wobble_amp * env * env;
                        float ax = cos_(b->wobble_axis), ay = sin_(b->wobble_axis);
                        float h = ang * 0.5f, sh = sin_(h);
                        float wq[4] = { cos_(h), ax * sh, ay * sh, 0.0f };
                        q_mul(wq, b->q_land, b->q);
                        q_norm(b->q);
                    } else {
                        for (int k = 0; k < 4; k++) b->q[k] = b->q_land[k];
                    }
                }
            }
            if (d->crit_high && !d->crit_burst && d->t >= d->roll_dur) {
                d->crit_burst = 1;
                for (int i = 0; i < 10; i++) {
                    float a = (2.0f * PI * i) / 10.0f - PI * 0.5f;
                    float sp = (i & 1) ? 58.0f : 42.0f;
                    add_bit(B_STAR, d->body[0].tx + cos_(a) * 32.0f, d->body[0].ty + sin_(a) * 32.0f,
                            cos_(a) * sp, sin_(a) * sp, 1.05f, (i & 1) ? 14.0f : 10.0f, (i & 1) ? 3.0f : -2.6f);
                }
            }
        }
    }
    float t = S.t;
    int petted = S.pet > 0.45f, e = petted ? FACE_PROUD : S.expr;
    pose_t p = pose_for(e);

    S.pet = max_(0, S.pet - dt * 0.55f);
    S.poke = max_(0, S.poke - dt * 2.4f);
    S.talk_s += (S.talk - S.talk_s) * min_(1, dt * 26);
    S.shape_s += (S.shape - S.shape_s) * min_(1, dt * 18);
    S.hear_s += (S.hear - S.hear_s) * min_(1, dt * 12);
    S.speak = S.talk > 0.02f ? 2.6f : max_(0, S.speak - dt * 1.6f);

    // Eyes never stay still: small glances, or following a finger.
    S.look_in -= dt;
    if (S.look_in < 0) {
        int calm = e == FACE_NEUTRAL || e == FACE_CURIOUS;
        S.look_in = rnd2(0.7f, calm ? 2.8f : 2.0f);
        float r = calm && rnd() < 0.4f ? 0.75f : 0.13f;
        S.lookx = rnd2(-r, r); S.looky = rnd2(-r, r) * 0.6f;
    }
    if (S.follow) { p.gx = S.fx; p.gy = S.fy; p.roll += S.fx * 0.05f; p.x += S.fx * 7; p.y += S.fy * 5; }
    else { p.gx = clamp_(p.gx + S.lookx, -1, 1); p.gy = clamp_(p.gy + S.looky, -1, 1); p.x += p.gx * 5; p.y += p.gy * 3; }

    // Eyes follow the bouncing 3D die when one is rolling!
    if (S.dice.active && S.dice.t < S.dice.roll_dur) {
        float gx = clamp_((S.dice.body[0].x - 180.0f) * (1.0f / 110.0f), -1.0f, 1.0f);
        float gy = clamp_((S.dice.body[0].y - 168.0f) * (1.0f / 110.0f), -1.0f, 1.0f);
        p.gx = mix_(p.gx, gx, 0.85f);
        p.gy = mix_(p.gy, gy, 0.85f);
        p.roll += gx * 0.06f;
    }

    // Living idle moment: occasional drifting firefly in the upper sky for Mango's eyes to track.
    if ((e == FACE_NEUTRAL || e == FACE_CURIOUS) && !S.follow && S.speak <= 0.01f && !petted) {
        if (S.firefly_t > 0.0f) {
            S.firefly_t = max_(0.0f, S.firefly_t - dt);
            float u = 1.0f - (S.firefly_t / max_(S.firefly_life, 0.1f));
            float ffx = sin_(u * 2.0f * PI) * 0.68f;
            float ffy = -0.58f + sin_(u * 4.0f * PI) * 0.16f;
            p.gx = clamp_(mix_(p.gx, ffx, 0.85f), -1.0f, 1.0f);
            p.gy = clamp_(mix_(p.gy, ffy, 0.85f), -1.0f, 1.0f);
            p.roll += ffx * 0.05f;
        } else if ((S.firefly_in -= dt) < 0.0f) {
            S.firefly_life = 4.2f;
            S.firefly_t = 4.2f;
            S.firefly_in = rnd2(12.0f, 20.0f);
        }
    } else {
        S.firefly_t = 0.0f;
    }

    // Breathing, slower and deeper when asleep.
    float slow = e == FACE_ASLEEP ? 1.5f : e == FACE_SLEEPY ? 1.9f : 2.5f, deep = e == FACE_ASLEEP ? 2.6f : 1.3f;
    p.y += sin_(t * slow) * deep;
    p.squash += sin_(t * slow + 0.6f) * 0.006f * deep;

    switch (e) {
    case FACE_GIGGLING:  p.y += fabs_(sin_(t * 13)) * -7; p.roll += sin_(t * 6.5f) * 0.045f; p.mo += sin_(t * 26) * 4; break;
    case FACE_LOVING:    p.eye += sin_(t * 7.5f) * 0.05f; p.roll += sin_(t * 2.2f) * 0.05f; break;
    case FACE_EXCITED:   p.y += fabs_(sin_(t * 8)) * -8; p.roll += sin_(t * 4) * 0.03f; break;
    case FACE_PROUD:     if (petted) { p.y = 3 + sin_(t * 2.5f) * 2; p.roll = sin_(t * 3.1f) * 0.06f; p.arc = 0.55f; p.blush = 1; p.x += sin_(t * 62) * 0.7f; } break;
    case FACE_YUMMY:     p.mx = sin_(t * 4.2f) * 13; p.roll += sin_(t * 4.2f) * 0.03f; break;
    case FACE_SILLY:     p.tongue += sin_(t * 9) * 0.14f; break;
    case FACE_DIZZY:     p.roll += sin_(t * 3.4f) * 0.13f; p.x += cos_(t * 3.4f) * 8; p.ms += sin_(t * 5) * 0.3f; break;
    case FACE_SLEEPY: {  // nods off, then catches itself
        float n = S.since * 0.24f; n -= (float)(int)n;
        float d = n < 0.8f ? smooth_(n / 0.8f) : 1 - smooth_((n - 0.8f) / 0.07f);
        p.y += d * 13; p.lidL += d * 0.36f; p.lidR += d * 0.32f; p.roll += d * 0.06f; break; }
    case FACE_CRYING:    p.y += sin_(t * 15) * 1.6f; p.mo += sin_(t * 15) * 3; break;
    case FACE_SAD:       p.mx += sin_(t * 19) * 0.8f; break;
    case FACE_WORRIED:   p.x += sin_(t * 40) * 0.8f; p.gx += sin_(t * 2.6f) * 0.5f; break;
    case FACE_GRUMPY:    p.y += S.since < 0.5f ? 5 : 0; break;
    case FACE_LISTENING: p.y -= S.hear_s * 5; p.pupil += S.hear_s * 0.10f; p.roll += sin_(t * 1.1f) * 0.03f; break;
    case FACE_THINKING:  p.gx += sin_(t * 0.9f) * 0.25f; break;
    case FACE_YAWNING:   if (S.since > 1.7f) { p.mo = 3; p.mr = 0; p.lidL = p.lidR = 0.5f; } break;
    default: break;
    }

    // Lip sync: loudness opens the mouth, brightness of the sound widens or rounds it.
    // Between words the mouth closes, even if the feeling comes with an open smile.
    float speak = min_(1, S.speak);
    if (speak > 0) {
        float a = S.talk_s, wide = S.shape_s - 0.5f;
        p.mo = mix_(p.mo, a * (p.mr > 0.5f ? 28 : 32), speak);
        p.mw = p.mw * mix_(1, 0.92f, speak) + (wide * 12 - 2) * a;
        p.mr = clamp_(mix_(p.mr, 0, speak * 0.6f) + max_(0, -wide) * 1.6f * a, 0, 1);
        p.ms *= 1 - 0.2f * speak;
        p.tongue *= 1 - 0.8f * speak;
        p.y -= a * 3.4f;
        p.browY -= a * 5;
        p.roll += sin_(t * 2.3f) * 0.03f * a;
    }
    if (S.poke > 0) { p.lidL = p.lidR = p.lowL = p.lowR = 1; p.arc = 0.2f; p.browA = -0.3f; p.browY = 6; }

    // Blinks, sometimes two in a row. Squinting and closed eyes don't need them.
    if (S.blink > 0) {
        S.blink += dt;
        if (S.blink > 0.27f) S.blink = 0;
    } else if ((S.blink_in -= dt) < 0) {
        S.blink = 0.001f;
        S.blink_in = rnd() < 0.18f ? 0.30f : rnd2(1.8f, 5.2f);
    }

    static const uint8_t group[NPARAM] = { 0,0,0,0,0,0, 1,1, 2,2, 3,3,3,3,3, 4,4,4,4,4,4,4, 5,5,5, 6,6,6,7, 8,8,8, 6 };
    static const float freq[9] = { 24, 17, 34, 17, 26, 7, 11, 19, 20 }, damp[9] = { 0.85f, 0.55f, 0.95f, 0.55f, 0.72f, 1, 0.55f, 0.32f, 0.62f };
    float *x = (float *)&S.now, *vel = (float *)&S.vel; const float *to = (const float *)&p;
    int n = (int)(dt * 240) + 1;
    for (int k = 0; k < n; k++)
        for (int i = 0; i < NPARAM; i++) spring(&x[i], &vel[i], to[i], freq[group[i]], damp[group[i]], dt / n);

    // Hearts, stars, tears and other small things that float off.
    S.bit_in -= dt;
    if (S.bit_in < 0) {
        float side = rnd() < 0.5f ? -1 : 1;
        S.bit_in = 0.5f;
        if (petted) { add_bit(B_HEART, 180 + side * rnd2(70, 120), 110, side * 6, -34, 1.5f, rnd2(9, 14), 0); S.bit_in = 0.42f; }
        else switch (e) {
        case FACE_LOVING:  add_bit(B_HEART, 180 + side * rnd2(60, 128), rnd2(100, 150), side * 8, -38, 1.7f, rnd2(9, 17), side * 0.3f); S.bit_in = 0.34f; break;
        case FACE_EXCITED: add_bit(B_STAR, 180 + side * rnd2(80, 140), rnd2(60, 240), side * 14, -14, 0.9f, rnd2(9, 17), side * 1.6f); S.bit_in = 0.2f; break;
        case FACE_PROUD:   add_bit(B_STAR, 180 + side * rnd2(95, 135), rnd2(70, 130), 0, -8, 1.0f, rnd2(10, 16), 0.8f); S.bit_in = 0.6f; break;
        case FACE_HAPPY:   if (S.since < 2.5f) add_bit(B_NOTE, 180 + side * rnd2(95, 125), 120, side * 9, -32, 1.6f, 13, side * 0.3f); S.bit_in = 0.75f; break;
        case FACE_ASLEEP:  add_bit(B_ZED, 246, 104, 15, -25, 2.8f, 9, 0.12f); S.bit_in = 1.2f; break;
        case FACE_CRYING:  add_bit(B_TEAR, 180 + side * 84, 206, side * 7, 30, 0.95f, 8, 0); S.bit_in = 0.24f; break;
        default: break;
        }
    }
    for (int i = 0; i < MAX_BITS; i++) {
        bit_t *b = &S.bits[i];
        if (!b->kind) continue;
        b->age += dt;
        if (b->age > b->life) { b->kind = B_NONE; continue; }
        if (b->kind == B_TEAR) b->vy += 190 * dt;
        if (b->kind == B_ZED) b->size += 6 * dt;
        b->x += (b->vx + (b->kind == B_HEART || b->kind == B_ZED ? sin_(t * 3 + i) * 12 : 0)) * dt;
        b->y += b->vy * dt;
        b->rot += b->vr * dt;
    }
}

// ---------------------------------------------------------------- drawing the face

static float blink_now(void)
{
    if (S.blink <= 0) return 0;
    float b = S.blink;
    return b < 0.08f ? smooth_(b / 0.08f) : b < 0.12f ? 1 : 1 - smooth_((b - 0.12f) / 0.15f);
}

static void lids(float a, float h, float side, float lid, float low, float grow)
{
    const pose_t *p = &S.now;
    enum { N = 9 };
    float top[N], bot[N];
    for (int i = 0; i < N; i++) {
        float u = -1.25f + 2.5f * i / (N - 1), tilt = p->slant * -u * side * h * 0.30f;
        float shut = h * (0.18f + p->arc * (u * u - 0.55f) * 0.62f);
        float open = 1 - lid, cheek = low * (1 - low) * 1.6f * (1 - u * u * 0.8f) * h * max_(0, p->arc);
        top[i] = mix_(-h * 1.14f, shut + tilt * 0.4f, lid) + (tilt + h * 0.26f * min_(1, fabs_(p->slant))) * open;
        bot[i] = mix_(h * 1.14f, shut + tilt * 0.4f, low) - cheek;
        if (top[i] > bot[i]) top[i] = bot[i] = (top[i] + bot[i]) * 0.5f;
    }
    for (int i = 0; i < N; i++) v(a * (-1.25f + 2.5f * i / (N - 1)), top[i] - grow);
    for (int i = N - 1; i >= 0; i--) v(a * (-1.25f + 2.5f * i / (N - 1)), bot[i] + grow * 0.75f);
}

#define EX 69
#define EY 168
static void eye(int side, const coat_t *c)
{
    const pose_t *p = &S.now;
    float b = blink_now(), yaw = p->gx * 0.05f;
    float lid = clamp_(side < 0 ? p->lidL : p->lidR, 0, 1), low = clamp_(side < 0 ? p->lowL : p->lowR, 0, 1);
    lid = max_(lid, b); low = max_(low, b);
    float a = 48 * p->eye * (1 - side * yaw), h = 57 * p->eye;
    mat_t keep = M;
    m_move(180 + side * EX, EY);
    m_turn(side * 0.05f);

    // Eyelid, then a dark liner that also becomes the line of a closed eye.
    const int wide_open = lid < 0.005f && low < 0.005f && fabs_(p->slant) < 0.005f;
    shape_t *s;
    if (wide_open) {
        begin(); oval(0, -1.8f, a + 4.6f, h + 5.4f, 0, 20); end(c->liner, 1, 0);
    } else {
        begin(); oval(0, 0, a + 3, h + 3, 0, 20); end(c->edge, 0.13f * smooth_(max_(lid, low * 0.6f) * 2), 0);
        begin(); oval(0, -1.8f, a + 4.6f, h + 5.4f, 0, 20); s = end(0, 1, 1); s->op = MASK_SET;
        float ly0 = s->y0, ly1 = s->y1;
        begin(); lids(a, h, side, lid, low, 5.4f); s = end(0, 1, 1); s->op = MASK_MUL;
        fill_mask(c->liner, 1, 1, ly0, ly1);
    }
    for (int i = 0; i < 2; i++) {
        float u = 0.80f + i * 0.13f, shut = 0.18f + p->arc * (u * u - 0.55f) * 0.62f, y = mix_(-sqrt_(1 - u * u) * 1.02f, shut, lid) * h, x = side * u * a;
        float lift = mix_(1, p->arc > 0 ? 0.5f : -0.5f, lid);
        pt l[3] = { { x, y }, { x + side * 7, y - (4 - i) * lift }, { x + side * 12, y - (10 - i * 4) * lift } };
        begin(); stroke(l, 3, 6, 4.4f, 1.6f); end(c->liner, 1, 0);
    }

    begin(); oval(0, 0, a, h, 0, 20); s = end(0, 1, 2); s->op = MASK_SET;
    float ey0 = s->y0, ey1 = s->y1;
    if (!wide_open) {
        begin(); lids(a, h, side, lid, low, 0); s = end(0, 1, 2); s->op = MASK_MUL;
    }
    s = fill_mask(c->white1, 1, 2, ey0, ey1); vertical(s, c->white, -h, h * 0.2f);

    float pic = clamp_(max_(p->heart, max_(p->star, p->spiral)), 0, 1);
    float ix = p->gx * 11 - side * 3, iy = p->gy * 12 + 2, r = 41 * p->eye * (1 - pic * 0.999f), wob = p->shine * sin_(S.t * 9 + side) * 1.6f;
    if (r > 2) {
        begin(); oval(ix, iy, r, r * 1.10f, 0, 36); end(c->pupil, 1, 2);
        begin(); oval(ix, iy, r - 3.2f, r * 1.10f - 3.2f, 0, 36); s = end(c->iris0, 1, 2); vertical(s, c->iris1, iy - r * 0.75f, iy + r * 0.95f);
        radial_oval(ix, iy + r * 0.70f, r * 0.66f, r * 0.42f, c->glow, 0.85f, 2);
        float q = clamp_(p->pupil, 0.4f, 1.5f) * r * 0.53f;
        begin(); oval(ix, iy - 1, q, q * 1.16f, 0, 30); end(c->pupil, 1, 2);
        float hx = ix - r * 0.34f - p->gx * 3, hy = iy - r * 0.42f - p->gy * 3;
        begin(); oval(hx, hy + wob, r * 0.30f, r * 0.34f, 0, 24); end(0xFFFFFF, 0.97f, 2);
        begin(); oval(ix + r * 0.40f, iy + r * 0.40f - wob, r * 0.13f, r * 0.14f, 0, 16); end(0xFFFFFF, 0.92f, 2);
        begin(); oval(ix + r * 0.10f, iy + r * 0.68f, r * 0.07f, r * 0.07f, 0, 12); end(0xFFFFFF, 0.8f, 2);
        if (p->shine > 0.4f) { begin(); oval(ix - r * 0.42f, iy + r * 0.42f + wob, r * 0.15f, r * 0.11f, 0, 14); end(0xFFFFFF, 0.85f * p->shine, 2); }
    }
    if (p->heart > 0.05f) {
        float k = 36 * p->eye * p->heart;
        begin(); heart(0, 4, k + 3); end(0xB3123F, 1, 2);
        begin(); heart(0, 4, k); s = end(0xFF6B93, 1, 2); vertical(s, 0xF0245C, -k * 0.7f, k);
        begin(); oval(-k * 0.45f, -k * 0.28f, k * 0.20f, k * 0.24f, 0, 16); end(0xFFFFFF, 0.95f, 2);
        begin(); oval(k * 0.50f, -k * 0.02f, k * 0.09f, k * 0.10f, 0, 12); end(0xFFFFFF, 0.8f, 2);
    }
    if (p->star > 0.05f) {
        float k = 44 * p->eye * p->star, turn = sin_(S.t * 3 + side) * 0.14f;
        begin(); oval(0, 2, k * 0.98f, k * 1.06f, 0, 36); s = end(c->iris0, 1, 2); vertical(s, c->iris1, -k, k);
        begin(); star(0, 2, k * 0.98f, 0.52f, 5, turn); end(0xE88A00, 1, 2);
        begin(); star(0, 2, k * 0.84f, 0.53f, 5, turn); s = end(0xFFF7B8, 1, 2); vertical(s, 0xFFC526, -k * 0.6f, k * 0.7f);
        begin(); oval(-k * 0.40f, -k * 0.46f, k * 0.15f, k * 0.17f, 0, 14); end(0xFFFFFF, 0.95f, 2);
    }
    if (p->spiral > 0.05f) {
        pt line[36];
        for (int i = 0; i < 36; i++) {
            float q = i / 35.0f, g = q * 4.6f * PI - S.t * 7 * side, d = 3 + q * 36 * p->eye * p->spiral;
            line[i] = (pt){ cos_(g) * d, 2 + sin_(g) * d };
        }
        begin(); stroke(line, 36, 5, 6, 5); end(c->liner, 1, 2);
    }
    if (p->tear > 0.03f) {  // water gathering at the lower lid
        float ty = h * (1.08f - p->tear * 0.34f) + sin_(S.t * 4 + side) * 1.2f;
        begin(); oval(0, ty + h * 0.32f, a * 1.05f, h * 0.36f, 0, 28); end(0x9FDDFF, 0.72f, 2);
        begin(); oval(-a * 0.25f, ty + h * 0.05f, a * 0.24f, h * 0.05f, 0, 14); end(0xFFFFFF, 0.9f, 2);
    }
    M = keep;

    // Brow
    float up = p->browY + (side < 0 ? p->browL : p->browR) - (p->eye - 1) * 40;
    float bx = 180 + side * (EX + 1), by = EY - 75 + up;
    pt q[9];
    for (int i = 0; i < 9; i++) {
        float u = -1 + i / 4.0f;
        q[i] = (pt){ bx + u * 21, by + u * u * 5 + -u * side * p->browA * 15 };
    }
    begin(); stroke(q, 9, side < 0 ? 4 : 8, 8, side < 0 ? 8 : 4); end(c->stripe, clamp_(p->brow, 0, 1), 0);
}

static float mouth_top(float u, float open)
{
    const pose_t *p = &S.now;
    float w = fabs_(u), smile = p->ms;
    float cat = 7.5f * sin_(PI * w) * (smile > 0 ? 1 : 1 + smile * 0.75f) - smile * 9 * u * u;
    float round = -open * 0.5f * sqrt_(1 - min_(1, u * u)) + open * 0.36f;
    return mix_(cat, round, clamp_(p->mr, 0, 1));
}

static void mouth(const coat_t *c)
{
    const pose_t *p = &S.now;
    float w = max_(p->mw, 6), open = max_(p->mo, 0), cy = 238, big = 1.28f;
    enum { N = 11 };
    pt top[N], bot[N];
    mat_t keep = M;
    m_move(180 + p->mx, cy); m_scale(big, big);
    for (int i = 0; i < N; i++) {
        float u = -1 + 2.0f * i / (N - 1), g = 1 - min_(1, u * u * 1.25f);
        float cat = mouth_top(u, open), half = sqrt_(1 - min_(1, u * u));
        top[i] = (pt){ u * w, cat };
        bot[i] = (pt){ u * w, mix_(cat + open * (sqrt_(g) * 0.55f + g * 0.45f), open * 0.5f * half + open * 0.36f, clamp_(p->mr, 0, 1)) };
    }
    if (p->tongue > 0.05f) {  // sticking out
        float l = 21 * p->tongue, tw = 10.5f;
        begin();
        curve((pt){ -tw, 4 }, (pt){ -tw - 1, l * 0.8f }, (pt){ -tw, l + 7 }, (pt){ 0, l + 8 }, 8);
        curve((pt){ 0, l + 8 }, (pt){ tw, l + 7 }, (pt){ tw + 1, l * 0.8f }, (pt){ tw, 4 }, 8);
        v(tw, 1); v(-tw, 1);
        shape_t *s = end(0xE8506F, 1, 0); vertical(s, 0xFF8FA3, 2, l + 8);
        pt m[4] = { { 0, 5 }, { 0, 5 + l * 0.25f }, { 0, 5 + l * 0.4f }, { 0, 5 + l * 0.55f } };
        begin(); stroke(m, 4, 2.4f, 2.2f, 1.6f); end(0xC23A5A, 0.7f, 0);
    }
    if (open > 1.2f) {
        begin(); for (int i = 0; i < N; i++) v(top[i].x, top[i].y);
        for (int i = N - 1; i >= 0; i--) v(bot[i].x, bot[i].y);
        shape_t *s = end(0, 1, 3); s->op = MASK_SET;
        s = fill_mask(0x5B0F26, 1, 3, s->y0, s->y1); vertical(s, 0x8E1D3A, 0, open);
        float ty = open * (p->mr > 0.5f ? 0.98f : 1.10f);
        begin(); oval(0, ty, w * 0.64f, open * 0.48f, 0, 24); s = end(0xFF93A6, 1, 3); vertical(s, 0xF0607E, ty - open * 0.45f, ty + open * 0.2f);
        if (p->fang > 0.3f && open > 7) {
            float k = min_(7, open * 0.36f);
            for (int d = -1; d <= 1; d += 2) {
                float x = d * w * 0.48f, y = mouth_top(0.48f, open) - 1;
                begin(); curve((pt){ x - 4, y }, (pt){ x - 3, y + k * 0.7f }, (pt){ x - 1, y + k }, (pt){ x, y + k + 0.5f }, 4);
                curve((pt){ x, y + k + 0.5f }, (pt){ x + 1, y + k }, (pt){ x + 3, y + k * 0.7f }, (pt){ x + 4, y }, 4); v(x + 4, y);
                end(0xFFFFFF, 1, 3);
            }
        }
        begin(); stroke(bot, N, 3, 3.4f, 3); end(c->line, 1, 0);
    }
    begin(); stroke(top, N, 4.2f, 4.2f, 4.2f); end(c->line, 1, 0);
    M = keep;

    // Nose, and the short line under it
    float ny = 217 + min_(0, -open * 0.05f);
    pt l[2] = { { 180, ny + 6 }, { 180 + p->mx * 0.8f, cy + mouth_top(0, open) * big } };
    if (p->mr < 0.6f) { begin(); stroke(l, 2, 3.4f, 3.4f, 3.4f); end(c->line, 1 - p->mr, 0); }
    m_move(180, ny); m_scale(1.18f, 1.18f); m_move(-180, -ny);
    begin();
    curve((pt){ 180, ny + 9 }, (pt){ 174, ny + 9 }, (pt){ 165, ny - 1 }, (pt){ 168, ny - 5 }, 7);
    curve((pt){ 168, ny - 5 }, (pt){ 171, ny - 9 }, (pt){ 189, ny - 9 }, (pt){ 192, ny - 5 }, 8);
    curve((pt){ 192, ny - 5 }, (pt){ 195, ny - 1 }, (pt){ 186, ny + 9 }, (pt){ 180, ny + 9 }, 7);
    shape_t *s = end(c->nose, 1, 0); vertical(s, c->nose1, ny - 6, ny + 9);
    begin(); oval(175, ny - 3.6f, 4.2f, 2.2f, 0, 12); end(0xFFFFFF, 0.75f, 0);
    M = keep;
}

static void small_things(const coat_t *c)
{
    for (int i = 0; i < MAX_BITS; i++) {
        const bit_t *b = &S.bits[i];
        if (!b->kind) continue;
        float q = b->age / b->life, a = min_(1, q * 7) * min_(1, (1 - q) * 3.2f), r = b->size * (0.55f + 0.45f * smooth_(q * 6));
        mat_t keep = M;
        m_reset(); m_move(b->x, b->y); m_turn(b->rot);
        shape_t *s;
        switch (b->kind) {
        case B_HEART: begin(); heart(0, 0, r); s = end(0xFF7FA0, a, 0); vertical(s, 0xF2326A, -r, r); begin(); oval(-r * 0.42f, -r * 0.32f, r * 0.17f, r * 0.2f, 0, 10); end(0xFFFFFF, a * 0.9f, 0); break;
        case B_STAR:  begin(); star(0, 0, r, 0.30f, 4, 0); end(c->spark, a, 0); begin(); star(0, 0, r * 0.55f, 0.38f, 4, 0); end(0xFFFFFF, a, 0); break;
        case B_ZED: { pt z[13]; for (int k = 0; k < 4; k++) { float f = k / 4.0f; z[k] = (pt){ mix_(-r, r, f) * 0.6f, -r * 0.6f }; z[k + 4] = (pt){ mix_(r, -r, f) * 0.6f, mix_(-r, r, f) * 0.6f }; z[k + 8] = (pt){ mix_(-r, r, f) * 0.6f, r * 0.6f }; }
            z[12] = (pt){ r * 0.6f, r * 0.6f }; begin(); stroke(z, 13, r * 0.30f, r * 0.30f, r * 0.30f); end(c->chalk, a, 0); break; }
        case B_NOTE: { pt n[5] = { { r * 0.28f, r * 0.55f }, { r * 0.28f, -r * 0.1f }, { r * 0.28f, -r * 0.8f }, { r * 0.6f, -r * 0.62f }, { r * 0.85f, -r * 0.2f } };
            begin(); oval(0, r * 0.6f, r * 0.36f, r * 0.28f, 0, 14); end(c->chalk, a, 0); begin(); stroke(n, 5, r * 0.18f, r * 0.2f, r * 0.12f); end(c->chalk, a, 0); break; }
        case B_TEAR:  begin(); drop(0, 0, r); s = end(0xD8F4FF, a, 0); vertical(s, 0x54B7F5, -r, r); begin(); oval(-r * 0.32f, r * 0.12f, r * 0.2f, r * 0.3f, 0, 10); end(0xFFFFFF, a, 0); break;
        case B_ASK: { pt k[12]; for (int j = 0; j < 10; j++) { float g = -PI + j / 9.0f * PI * 1.35f; k[j] = (pt){ cos_(g) * r * 0.5f, -r * 0.5f + sin_(g) * r * 0.5f }; } k[10] = (pt){ 0, r * 0.12f }; k[11] = (pt){ 0, r * 0.38f };
            begin(); stroke(k, 12, r * 0.26f, r * 0.28f, r * 0.26f); end(c->chalk, a, 0); begin(); oval(0, r * 0.86f, r * 0.17f, r * 0.17f, 0, 12); end(c->chalk, a, 0); break; }
        case B_BANG:  { pt k[2] = { { 0, -r }, { 0, r * 0.3f } }; begin(); stroke(k, 2, r * 0.42f, r * 0.34f, r * 0.24f); end(c->chalk, a, 0); begin(); oval(0, r * 0.86f, r * 0.18f, r * 0.18f, 0, 12); end(c->chalk, a, 0); break; }
        default: break;
        }
        M = keep;
    }
}

// Original hero-suit domino mask and forehead crest styled for each coat (drawn inside build() before eyes).
static void hero_mask(void)
{
    typedef struct {
        uint32_t mask0, mask1, trim, emblem, glow;
        uint8_t emblem_kind;  // 0 = star, 1 = diamond, 2 = heart
    } suit_t;
    static const suit_t hero_suits[FACE_COATS] = {
        { 0xFF3B2F, 0xFF8C1A, 0xFFD93D, 0xFFF3A6, 0xFFB703, 0 },  // Apricot: Solar Dash
        { 0x0077FF, 0x00E5FF, 0x7CFFE8, 0xE0FFFF, 0x00D4FF, 1 },  // Midnight: Cyber Star
        { 0xE01E84, 0xFF6BB5, 0xF7D6FF, 0xFFE680, 0xFF9CE3, 2 },  // Blossom: Ribbon Spark
        { 0x168AAD, 0x48CAE4, 0xFFFFFF, 0xFF4D6D, 0xFFE66D, 0 },  // Snow: Turbo Frost
        { 0x0E9F6E, 0x34D399, 0xFDE047, 0xFFF9C4, 0x6EE7B7, 1 },  // Mint: Emerald Leap
        { 0x9B5DE5, 0x00BBF9, 0xFEE440, 0xFFFFFF, 0xF15BB5, 0 },  // Rainbow: Prism Hero
    };
    static const suit_t custom_suits[12] = {
        { 0xD90429, 0xFF4D6D, 0xFFD166, 0xFFF3B0, 0xFF8FA3, 0 },  // 1: red
        { 0xF4511E, 0xFF9E00, 0xFFF176, 0xFFFFFF, 0xFFCC80, 0 },  // 2: orange
        { 0xEAB308, 0xFDE047, 0xFFFFFF, 0xFEF08A, 0xFACC15, 0 },  // 3: yellow
        { 0x65A30D, 0xA3E635, 0xFEF9C3, 0xFFFFFF, 0xBEF264, 1 },  // 4: lime
        { 0x0E9F6E, 0x34D399, 0xFDE047, 0xFFF9C4, 0x6EE7B7, 1 },  // 5: green
        { 0x0F766E, 0x2DD4BF, 0xE0F2FE, 0xFFFFFF, 0x5EEAD4, 1 },  // 6: teal
        { 0x0096C7, 0x48CAE4, 0xFFFFFF, 0xE0FBFC, 0x90E0EF, 1 },  // 7: cyan
        { 0x1D4ED8, 0x3B82F6, 0xBFDBFE, 0xFFFFFF, 0x60A5FA, 0 },  // 8: blue
        { 0x6D28D9, 0xA855F7, 0xF3E8FF, 0xFDE047, 0xC084FC, 2 },  // 9: purple
        { 0xDB2777, 0xF472B6, 0xFCE7F3, 0xFFE680, 0xF9A8D4, 2 },  // 10: pink
        { 0xCBD5E1, 0xFFFFFF, 0x38BDF8, 0x0EA5E9, 0xE2E8F0, 0 },  // 11: white
        { 0x111827, 0x374151, 0xFBBF24, 0xFDE68A, 0x6B7280, 1 },  // 12: black
    };
    suit_t dyn;
    const suit_t *su = &hero_suits[S.coat];
    if (S.costume_color >= 1 && S.costume_color <= 12) {
        dyn = custom_suits[S.costume_color - 1];
        dyn.emblem_kind = hero_suits[S.coat].emblem_kind;
        su = &dyn;
    } else if (S.costume_color == 13 || (S.costume_color == 0 && S.coat == 5)) {
        float h = S.t * 0.22f;
        dyn.mask0 = hsv_rgb(h, 0.90f, 0.95f);
        dyn.mask1 = hsv_rgb(h + 0.35f, 0.90f, 0.98f);
        dyn.trim = hsv_rgb(h + 0.16f, 0.65f, 1.0f);
        dyn.emblem = 0xFFFFFF;
        dyn.glow = hsv_rgb(h + 0.55f, 0.70f, 1.0f);
        dyn.emblem_kind = hero_suits[S.coat].emblem_kind;
        su = &dyn;
    }
    mat_t keep = M;

    // Helper contour for a swept cat-wing domino mask leaving nose and mouth completely clear.
    static const pt mask_pts[12] = {
        {  38.0f, 130.0f }, {  86.0f, 108.0f }, { 138.0f, 120.0f }, { 180.0f, 146.0f },
        { 222.0f, 120.0f }, { 274.0f, 108.0f }, { 322.0f, 130.0f }, { 300.0f, 192.0f },
        { 246.0f, 224.0f }, { 180.0f, 194.0f }, { 114.0f, 224.0f }, {  60.0f, 192.0f },
    };

    // Outer metallic trim border (slightly scaled up around the mask center).
    m_move(180.0f, 168.0f);
    m_scale(1.045f, 1.075f);
    m_move(-180.0f, -168.0f);
    begin();
    for (int i = 0; i < 12; i++) v(mask_pts[i].x, mask_pts[i].y);
    end(su->trim, 0.96f, 0);
    M = keep;

    // Inner gradient mask body.
    begin();
    for (int i = 0; i < 12; i++) v(mask_pts[i].x, mask_pts[i].y);
    shape_t *body = end(su->mask0, 0.95f, 0);
    vertical(body, su->mask1, 112.0f, 222.0f);

    // Subtle cheek wing trim accents on outer temples.
    for (int d = -1; d <= 1; d += 2) {
        pt wing[3] = {
            { 180.0f + d * 124.0f, 142.0f },
            { 180.0f + d * 144.0f, 128.0f },
            { 180.0f + d * 134.0f, 162.0f },
        };
        begin(); stroke(wing, 3, 4.5f, 3.6f, 2.0f); end(su->glow, 0.85f, 0);
    }

    // Centered forehead crest medallion with coat-matched emblem.
    begin(); oval(180.0f, 74.0f, 18.0f, 18.0f, 0, 16); end(su->trim, 0.96f, 0);
    begin(); oval(180.0f, 74.0f, 14.0f, 14.0f, 0, 16); end(su->mask0, 0.98f, 0);
    begin();
    if (su->emblem_kind == 0) {
        star(180.0f, 74.0f, 10.5f, 0.45f, 5, 0.0f);
    } else if (su->emblem_kind == 1) {
        v(180.0f, 62.5f); v(190.5f, 74.0f); v(180.0f, 85.5f); v(169.5f, 74.0f);
    } else {
        heart(180.0f, 75.0f, 8.2f);
    }
    end(su->emblem, 1.0f, 0);
    // Subtle animated metallic sheen ellipse across forehead crest (0 polygon points, Flash only).
    begin();
    oval(175.0f + sin_(S.t * 1.4f) * 3.0f, 69.0f, 5.2f, 2.6f, 0, 12);
    end(0xFFFFFF, 0.55f, 0);
}

static void build(void)
{
    const coat_t *c = &coats[S.coat];
    const pose_t *p = &S.now;
    npts = nshapes = 0;
    m_reset();
    m_move(180, 200); m_turn(p->roll); m_scale(1 + p->squash * 0.6f, 1 - p->squash); m_move(-180 + p->x, -200 + p->y);
    mat_t head = M;

    // Fur: a pale muzzle, forehead stripes and cheek stripes, which move a little less than the eyes.
    m_move(-p->x * 0.25f, -p->y * 0.25f);
    radial_oval(180, 268, 114, 82, c->muzzle, c->muzzle_a, 0);
    radial_oval(180, 158, 26, 92, c->muzzle, c->muzzle_a * 0.45f, 0);
    static const float mark[7][5] = { { 180, 18, 180, 74, 13 }, { 150, 24, 157, 66, 11 }, { 210, 24, 203, 66, 11 },
        { 14, 172, 50, 180, 10 }, { 20, 206, 52, 205, 9 }, { 346, 172, 310, 180, 10 }, { 340, 206, 308, 205, 9 } };
    for (int i = 0; i < 7; i++) {
        const float *k = mark[i];
        pt l[3] = { { k[0], k[1] }, { (k[0] + k[2]) / 2, (k[1] + k[3]) / 2 }, { k[2], k[3] } };
        begin(); stroke(l, 3, k[4], k[4] * 0.86f, 3); end(c->stripe, c->stripe_a, 0);
    }
    M = head;

    // Blush
    for (int d = -1; d <= 1; d += 2) {
        float bx = 180 + d * 111, by = 232, k = clamp_(p->blush, 0, 1.3f);
        radial_oval(bx, by, 40, 26, c->blush, min_(1, k * 0.72f), 0);
        float dash = clamp_((k - 0.8f) * 3, 0, 1);
        for (int j = -1; j <= 1 && dash > 0; j++) {
            pt l[2] = { { bx + j * 11 + 3, by - 6 }, { bx + j * 11 - 3, by + 6 } };
            begin(); stroke(l, 2, 3, 3, 3); end(c->nose1, dash * 0.75f, 0);
        }
    }
    // Whiskers
    for (int i = 0; i < 4; i++) {
        float d = i & 1 ? 1 : -1, r = i >> 1, sway = sin_(S.t * 1.7f + i) * 1.2f + p->whisk * (4 + r * 3);
        pt l[5];
        for (int j = 0; j < 5; j++) {
            float u = j / 4.0f;
            l[j] = (pt){ 180 + d * (86 + u * 70), 243 + r * 14 + u * u * (r * 12 - 9 + sway) - u * (6 - r * 6) };
        }
        begin(); stroke(l, 5, 3, 2.4f, 1); end(c->whisker, 0.9f, 0);
    }
    mouth(c);
    if (S.costume) {
        hero_mask();
    }
    eye(-1, c);
    eye(1, c);

    if (S.expr == FACE_THINKING) {
        for (int i = 0; i < 3; i++) {
            float k = max_(0, sin_(S.t * 4.5f - i * 0.9f));
            m_reset();
            begin(); oval(248 + i * 19, 74 + i * 10 - k * 6, 5 + k * 1.6f, 5 + k * 1.6f, 0, 16); end(c->chalk, 0.55f + 0.45f * k, 0);
        }
    }
    if (S.expr == FACE_WORRIED || S.expr == FACE_CONFUSED) {
        m_reset();
        float k = S.since * 0.6f; k -= (float)(int)k;
        begin(); drop(300, 104 + k * 24, 9); shape_t *s = end(0xE4F8FF, min_(1, (1 - k) * 3) * min_(1, k * 8), 0); vertical(s, 0x67C0F7, 90 + k * 24, 116 + k * 24);
    }
    if (S.expr == FACE_GRUMPY) {
        m_reset(); m_move(292, 88); float z = 1 + sin_(S.t * 6) * 0.08f; m_scale(z, z);
        for (int i = 0; i < 4; i++) {
            m_turn(PI / 2);
            begin(); pt l[5]; for (int j = 0; j < 5; j++) { float u = j / 4.0f; l[j] = (pt){ 4 + (1 - u) * (1 - u) * 13, 4 + u * u * 13 }; }
            stroke(l, 5, 4.5f, 5, 4.5f); end(0xE5203A, 1, 0);
        }
    }
    small_things(c);
    if (S.firefly_t > 0.0f) {
        float u = 1.0f - (S.firefly_t / max_(S.firefly_life, 0.1f));
        float fa = min_(1.0f, u * 5.0f) * min_(1.0f, (1.0f - u) * 5.0f);
        float fx = 180.0f + sin_(u * 2.0f * PI) * 112.0f;
        float fy = 82.0f + sin_(u * 4.0f * PI) * 26.0f;
        float pulse = 0.78f + 0.22f * sin_(S.t * 10.0f);
        m_reset();
        begin(); oval(fx, fy, 11.0f * pulse, 11.0f * pulse, 0, 12); end(0xFFF3A6, 0.42f * fa, 0);
        begin(); oval(fx, fy, 4.0f, 4.0f, 0, 10); end(0xFFFFFF, 0.95f * fa, 0);
    }
}

// ---------------------------------------------------------------- turning shapes into pixels

// Compact fixed-point active edge: 12 bytes, so the band's edge list lives in internal RAM.
// x and slope are 16.16 fixed point (slope is dx per sub-row); sy0 packs (first_subrow << 1) | down.
typedef struct { int32_t x, slope; uint16_t sy0, sy1; } edge_t;

// Each drawing thread needs its own working rows, so two cores can draw different parts of a frame.
// Only one mask is ever active at a time (mouth, eye liner, or eye white).
#define MAX_EDGES 144
#define MAX_BAND 8
typedef struct {
    int16_t add[W + 4];
    uint32_t row[W];
    uint8_t cov[W + 4], mask[W + 4];
    int m_lo, m_hi, m_in, m_out;  // active mask: range in use, and the part that is fully covered
    int32_t xs[24];               // scanline crossings, kept in internal RAM (not PSRAM stack)
    int8_t dir[24];
    uint8_t near[MAX_SHAPES];     // the shapes in the rows being drawn, and where their edges start
    uint16_t first[MAX_SHAPES + 1];
    edge_t edges[MAX_EDGES];
} work_t;
static work_t works[FACE_THREADS];
static int most_edges;

// Finds the shapes and edges that matter to the rows from y0 to y1. Returns the number of shapes.
static int gather(work_t *w, int y0, int y1)
{
    const int sy_min = y0 * SUB, sy_max = y1 * SUB - 1;
    const float top = y0 + 0.5f / SUB, bottom = y1 - 0.5f / SUB;
    int count = 0, m = 0;
    for (int i = 0; i < nshapes; i++) {
        int in = shape_y1[i] > y0 && shape_y0[i] < y1;
        if (!in && !shape_is_mask[i]) continue;  // SRAM check skips PSRAM dereference for out-of-band FILL shapes
        const shape_t *s = &shapes[i];
        w->near[count] = (uint8_t)i;
        w->first[count++] = (uint16_t)m;
        if (!in || s->kind != POLY || s->op == FILL_MASK) continue;
        const pt *p = &pts[s->first], *end_p = p + s->count;
        const float *slp = &edge_slope[s->first];
        pt a = end_p[-1];
        int above = a.y <= top, below = a.y > bottom;
        for (; p < end_p; p++, slp++) {
            pt b = *p;
            int above2 = b.y <= top, below2 = b.y > bottom;
            // An edge matters if at least one sub-row in [sy_min, sy_max] lies strictly inside [ey0, ey1).
            if (!(above & above2) && !(below & below2) && a.y != b.y && m < MAX_EDGES) {
                int down = b.y > a.y;
                float ey0 = down ? a.y : b.y, ey1 = down ? b.y : a.y;
                // Sub-row sy has centre (sy + 0.5) / SUB. We need ey0 <= (sy + 0.5)/SUB < ey1.
                float f0 = ey0 * SUB - 0.5f, f1 = ey1 * SUB - 0.5f;
                int i0 = (int)f0; if ((float)i0 < f0) i0++;
                int i1 = (int)f1; if ((float)i1 >= f1) i1--;
                if (i0 < sy_min) i0 = sy_min;
                if (i1 > sy_max) i1 = sy_max;
                if (i0 <= i1) {
                    float ex = down ? a.x : b.x;
                    float slope_row = *slp;
                    float x0_px = ex + ((i0 + 0.5f) / SUB - ey0) * slope_row;
                    edge_t *q = &w->edges[m++];
                    q->x = (int32_t)(x0_px * 65536.0f);
                    q->slope = (i0 < i1) ? (int32_t)(slope_row * (65536.0f / SUB)) : 0;
                    q->sy0 = (uint16_t)((i0 << 1) | down);
                    q->sy1 = (uint16_t)i1;
                }
            }
            a = b; above = above2; below = below2;
        }
    }
    w->first[count] = (uint16_t)m;
    if (m > most_edges) most_edges = m;
    return count;
}

// Analytical coverage for an affine-transformed ellipse (zero polygon edges, zero sorting).
static void FACE_HOT ellipse_coverage(work_t *w, const shape_t *s, int y, int whole, uint8_t *out, int *x0, int *x1, int *s0, int *s1)
{
    const float cx = s->ex, cy = s->ey, slope_x = s->eslope, kx = s->ekx, c_rad = s->ec;
    int lo = W, hi = -1, full0 = 0, full1 = W - 1, hits = 0;
    int16_t *add = w->add;

    for (int k = 0; k < SUB; k++) {
        float dy = y + (k + 0.5f) / SUB - cy;
        float rem = c_rad - dy * dy;
        if (rem <= 0) { full1 = -1; continue; }
        float xm = cx + slope_x * dy, hx = kx * sqrt_(rem);
        float l = xm - hx, r = xm + hx;
        if (l < 0) l = 0; else if (l > W) l = W;
        if (r < 0) r = 0; else if (r > W) r = W;
        if (r <= l) { full1 = -1; continue; }
        int fl = (int)(l * 64.0f), fr = (int)(r * 64.0f), il = fl >> 6, ir = fr >> 6;
        fl &= 63; fr &= 63;
        add[il] += (int16_t)(64 - fl); add[il + 1] += (int16_t)fl;
        add[ir] -= (int16_t)(64 - fr); add[ir + 1] -= (int16_t)fr;
        if (il < lo) lo = il;
        if (ir > hi) hi = ir;
        if (il + 1 > full0) full0 = il + 1;
        if (ir - 1 < full1) full1 = ir - 1;
        hits++;
    }
    if (hits < SUB) full1 = -1;
    if (hi >= W) hi = W - 1;
    if (full1 - full0 < 8) { full0 = hi + 1; full1 = hi; }
    int sum = 0;
#define COVER(x) do { sum += add[x]; add[x] = 0; int c = sum <= 0 ? 0 : (sum * 255 >> (SUB == 4 ? 8 : 7)); out[x] = (uint8_t)(c > 255 ? 255 : c); } while (0)
    for (int x = lo; x < full0 && x <= hi; x++) COVER(x);
    if (full0 <= full1) {
        sum += add[full0]; add[full0] = 0;
        if (whole) memset(out + full0, 255, (size_t)(full1 - full0 + 1));
        for (int x = full1 + 1; x <= hi; x++) COVER(x);
    }
    if (hi >= 0) { add[hi + 1] = 0; add[hi + 2] = 0; }
    *x0 = lo; *x1 = hi; *s0 = full0; *s1 = full1;
}

// How much of each pixel in row y a shape covers, 0 to 255, from *x0 to *x1.
// From *s0 to *s1 every pixel is fully covered. There, out is only written if whole is set.
static void FACE_HOT coverage(work_t *w, int index, int y, int whole, uint8_t *out, int *x0, int *x1, int *s0, int *s1)
{
    const edge_t *first = &w->edges[w->first[index]], *last = &w->edges[w->first[index + 1]];
    int lo = W, hi = -1, full0 = 0, full1 = W - 1;
    int16_t *add = w->add;
    int32_t *xs = w->xs;
    int8_t *dir = w->dir;
    const int base_sy = y * SUB;

    for (int k = 0; k < SUB; k++) {
        const int sy = base_sy + k;
        int c = 0;
        for (const edge_t *e = first; e < last; e++) {
            const int e_sy0 = e->sy0 >> 1;
            if (sy < e_sy0 || sy > e->sy1) continue;
            if (c >= 24) break;
            xs[c] = e->x + (sy - e_sy0) * e->slope;
            dir[c] = (e->sy0 & 1) ? 1 : -1;
            c++;
        }
        if (c == 0) { full1 = -1; continue; }
        if (c == 2) {
            int32_t l = xs[0], r = xs[1];
            if (l > r) { int32_t t = l; l = r; r = t; }
            if (l < 0) l = 0; else if (l > (W << 16)) l = W << 16;
            if (r < 0) r = 0; else if (r > (W << 16)) r = W << 16;
            if (r > l) {
                int fl = l >> 10, fr = r >> 10, il = fl >> 6, ir = fr >> 6;
                fl &= 63; fr &= 63;
                add[il] += (int16_t)(64 - fl); add[il + 1] += (int16_t)fl;
                add[ir] -= (int16_t)(64 - fr); add[ir + 1] -= (int16_t)fr;
                if (il < lo) lo = il;
                if (ir > hi) hi = ir;
                if (il + 1 > full0) full0 = il + 1;
                if (ir - 1 < full1) full1 = ir - 1;
            } else {
                full1 = -1;
            }
            continue;
        }
        for (int i = 1; i < c; i++) {
            int32_t x = xs[i]; int8_t d = dir[i]; int q = i;
            while (q > 0 && xs[q - 1] > x) { xs[q] = xs[q - 1]; dir[q] = dir[q - 1]; q--; }
            xs[q] = x; dir[q] = d;
        }
        int runs = 0;
        for (int i = 0, wind = 0; i + 1 < c; i++) {
            wind += dir[i];
            if (!wind) continue;
            int32_t l = xs[i], r = xs[i + 1];
            if (l < 0) l = 0; else if (l > (W << 16)) l = W << 16;
            if (r < 0) r = 0; else if (r > (W << 16)) r = W << 16;
            if (r <= l) continue;
            int fl = l >> 10, fr = r >> 10, il = fl >> 6, ir = fr >> 6;
            fl &= 63; fr &= 63;
            add[il] += (int16_t)(64 - fl); add[il + 1] += (int16_t)fl;
            add[ir] -= (int16_t)(64 - fr); add[ir + 1] -= (int16_t)fr;
            if (il < lo) lo = il;
            if (ir > hi) hi = ir;
            if (il + 1 > full0) full0 = il + 1;
            if (ir - 1 < full1) full1 = ir - 1;
            runs++;
        }
        if (runs != 1) full1 = -1;  // empty or in pieces: go pixel by pixel
    }
    if (hi >= W) hi = W - 1;
    if (full1 - full0 < 8) { full0 = hi + 1; full1 = hi; }
    int sum = 0;
    for (int x = lo; x < full0 && x <= hi; x++) COVER(x);
    if (full0 <= full1) {
        // Inside, only the first pixel can still change the sum, and there it reaches the full amount.
        sum += add[full0]; add[full0] = 0;
        if (whole) memset(out + full0, 255, (size_t)(full1 - full0 + 1));
        for (int x = full1 + 1; x <= hi; x++) COVER(x);
    }
    if (hi >= 0) { add[hi + 1] = 0; add[hi + 2] = 0; }
    *x0 = lo; *x1 = hi; *s0 = full0; *s1 = full1;
}

#define R(c) (int)((c) >> 16 & 255)
#define G(c) (int)((c) >> 8 & 255)
#define B(c) (int)((c) & 255)

static inline uint32_t between(uint32_t a, uint32_t b, int q)  // q: 0 to 256
{
    uint32_t rb = ((a & 0xFF00FF) * (uint32_t)(256 - q) + (b & 0xFF00FF) * (uint32_t)q) >> 8 & 0xFF00FF;
    uint32_t g = ((a & 0x00FF00) * (uint32_t)(256 - q) + (b & 0x00FF00) * (uint32_t)q) >> 8 & 0x00FF00;
    return rb | g;
}
static inline uint32_t roomy(uint32_t c)  // leaves room for the dither, so that adding it can't overflow
{
    int r = R(c), g = G(c), b = B(c);
    return (uint32_t)((r > 248 ? 248 : r) << 16 | (g > 252 ? 252 : g) << 8 | (b > 248 ? 248 : b));
}

#if FACE_SWAP_BYTES
static inline uint32_t to_565(uint32_t o)
{
    return ((o >> 16) & 0x00F8u) | ((o >> 13) & 0x0007u) | ((o & 0x1C00u) << 3) | ((o & 0x00F8u) << 5);
}
#else
static inline uint32_t to_565(uint32_t o)
{
    return ((o >> 8) & 0xF800u) | ((o >> 5) & 0x07E0u) | ((o >> 3) & 0x001Fu);
}
#endif

// Out-of-line IRAM helper so the RGB888->RGB565 dither loop gets all Xtensa registers with zero stack spills.
static void FACE_HOT FACE_NOINLINE row_to_565(const uint32_t *row, const uint32_t *d, uint16_t *out, int from, int to)
{
    const uint32_t d0 = d[0], d1 = d[1], d2 = d[2], d3 = d[3];
    if (from > 0) memset(out, 0, (size_t)from * sizeof(uint16_t));
    int x = from;
    while (x < to && (x & 3)) { out[x] = (uint16_t)to_565(row[x] + d[x & 3]); x++; }
    const int x_end = to & ~3;
    if (((uintptr_t)out & 3u) == 0) {
        uint32_t *o32 = (uint32_t *)(void *)(out + x);
        for (; x < x_end; x += 4, o32 += 2) {
            uint32_t p0 = to_565(row[x]     + d0);
            uint32_t p1 = to_565(row[x + 1] + d1);
            o32[0] = p0 | (p1 << 16);
            uint32_t p2 = to_565(row[x + 2] + d2);
            uint32_t p3 = to_565(row[x + 3] + d3);
            o32[1] = p2 | (p3 << 16);
        }
    } else {
        for (; x < x_end; x += 4) {
            out[x]     = (uint16_t)to_565(row[x]     + d0);
            out[x + 1] = (uint16_t)to_565(row[x + 1] + d1);
            out[x + 2] = (uint16_t)to_565(row[x + 2] + d2);
            out[x + 3] = (uint16_t)to_565(row[x + 3] + d3);
        }
    }
    for (; x < to; x++) out[x] = (uint16_t)to_565(row[x] + d[x & 3]);
    if (to < W) memset(out + to, 0, (size_t)(W - to) * sizeof(uint16_t));
}

// ---------------------------------------------------------------- Cat Aesthetic Themes, SDF Typography, Timepiece & 3D Dice (100% Flash / I-cache, +0 B IRAM)

typedef struct {
    uint32_t glass_bg, glass_hi, rim_a, rim_b, text, glow;
    uint32_t die_base, die_hi, die_edge;
    uint8_t motif;  // 0=sunburst, 1=crescent, 2=sakura, 3=snowflake, 4=leaf, 5=prism
} coat_art_t;

static const coat_art_t coat_arts[FACE_COATS] = {
    // 0: Apricot (warm sunlit amber & cream)
    { 0x2B150A, 0x6B3A1E, 0xFFB703, 0xFF6B35, 0xFFF7E8, 0xFFD166, 0xFFF1D6, 0xFFBA66, 0xB85514, 0 },
    // 1: Midnight (starry indigo, cyan & champagne gold)
    { 0x0A1033, 0x233378, 0x64DFDF, 0xFFD166, 0xF0F6FF, 0xA8C8FF, 0x283675, 0x5B73D9, 0xFFD166, 1 },
    // 2: Blossom (velvet plum-rose & sakura pearl)
    { 0x2E0F27, 0x6E2A5C, 0xFF7EB6, 0xFFD6E7, 0xFFF4F8, 0xFFB3D1, 0xFFE6F0, 0xF48FB1, 0xC2185B, 2 },
    // 3: Snow (glacier slate & aurora crystal)
    { 0x0F243B, 0x28547E, 0x72EFDD, 0x4EA8DE, 0xFFFFFF, 0xBDE0FE, 0xE8F6FF, 0x90CAF9, 0x1D4ED8, 3 },
    // 4: Mint (deep botanical jade & sunlit gold)
    { 0x0A2B22, 0x1D614E, 0x34D399, 0xFDE047, 0xF0FFF8, 0x6EE7B7, 0xD1FAE5, 0x34D399, 0x047857, 4 },
    // 5: Rainbow (twilight glass & animated HSV prism)
    { 0x190F36, 0x452778, 0xF15BB5, 0x00BBF9, 0xFFFFFF, 0xFEE440, 0xF5ECFF, 0xC084FC, 0x00BBF9, 5 },
};

static inline float sd_seg(float px, float py, float ax, float ay, float bx, float by)
{
    float pax = px - ax, pay = py - ay;
    float bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = denom > 1e-6f ? clamp_((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
    float dx = pax - bax * h, dy = pay - bay * h;
    return sqrt_(dx * dx + dy * dy);
}

// Exact signed-unsigned distance to a semicircle centered at (cx,cy), radius r.
// dir: 0=top (y<=cy), 1=bottom (y>=cy), 2=left (x<=cx), 3=right (x>=cx)
static inline float sd_semi(float px, float py, float cx, float cy, float r, int dir)
{
    float dx = px - cx, dy = py - cy;
    int inside = (dir == 0) ? (dy <= 0.0f) : (dir == 1) ? (dy >= 0.0f) : (dir == 2) ? (dx <= 0.0f) : (dx >= 0.0f);
    if (inside) {
        return fabs_(sqrt_(dx * dx + dy * dy) - r);
    }
    if (dir == 0 || dir == 1) {
        float ex = dx < 0.0f ? -r : r;
        float ddx = dx - ex;
        return sqrt_(ddx * ddx + dy * dy);
    }
    float ey = dy < 0.0f ? -r : r;
    float ddy = dy - ey;
    return sqrt_(dx * dx + ddy * ddy);
}

static inline float sd_ellipse_stroke(float px, float py, float rx, float ry)
{
    float nx = px / max_(rx, 0.01f), ny = py / max_(ry, 0.01f);
    float d = sqrt_(nx * nx + ny * ny);
    return fabs_(d - 1.0f) * min_(rx, ry);
}

// Smooth anti-aliased humanist vector SDF distance for digits, clock punctuation & dice/HUD labels.
// Coordinates: x in [-0.35, +0.35], y in [-0.46, +0.46] (y down).
static float FACE_NOINLINE sdf_char_dist(char ch, float x, float y)
{
    float d = 10.0f;
    switch (ch) {
    case '0':
        d = sd_ellipse_stroke(x, y, 0.25f, 0.37f);
        break;
    case '1':
        d = min_(sd_seg(x, y, 0.04f, -0.37f, 0.04f, 0.37f),
                 min_(sd_seg(x, y, -0.14f, -0.22f, 0.04f, -0.37f),
                      sd_seg(x, y, -0.16f, 0.37f, 0.22f, 0.37f)));
        break;
    case '2':
        d = sd_semi(x, y, 0.0f, -0.17f, 0.21f, 0);
        d = min_(d, sd_seg(x, y, 0.21f, -0.17f, 0.16f, -0.02f));
        d = min_(d, sd_seg(x, y, 0.16f, -0.02f, -0.23f, 0.37f));
        d = min_(d, sd_seg(x, y, -0.23f, 0.37f, 0.24f, 0.37f));
        break;
    case '3':
        d = min_(sd_semi(x, y, -0.01f, -0.19f, 0.19f, 0),
                 sd_semi(x, y, -0.01f, -0.19f, 0.19f, 3));
        d = min_(d, sd_semi(x, y, 0.0f, 0.18f, 0.20f, 1));
        d = min_(d, sd_semi(x, y, 0.0f, 0.18f, 0.20f, 3));
        d = min_(d, sd_seg(x, y, -0.06f, -0.01f, 0.05f, -0.01f));
        break;
    case '4':
        d = min_(sd_seg(x, y, 0.13f, -0.37f, 0.13f, 0.37f),
                 min_(sd_seg(x, y, 0.13f, -0.37f, -0.25f, 0.12f),
                      sd_seg(x, y, -0.25f, 0.12f, 0.26f, 0.12f)));
        break;
    case '5':
        d = min_(sd_seg(x, y, -0.20f, -0.37f, 0.21f, -0.37f),
                 sd_seg(x, y, -0.20f, -0.37f, -0.20f, -0.03f));
        d = min_(d, sd_seg(x, y, -0.20f, -0.03f, 0.02f, -0.04f));
        d = min_(d, sd_semi(x, y, 0.02f, 0.16f, 0.21f, 3));
        d = min_(d, sd_semi(x, y, 0.0f, 0.16f, 0.22f, 1));
        break;
    case '6':
        d = sd_ellipse_stroke(x, y - 0.15f, 0.22f, 0.22f);
        d = min_(d, sd_seg(x, y, -0.22f, 0.14f, -0.20f, -0.10f));
        d = min_(d, sd_semi(x, y, 0.02f, -0.13f, 0.23f, 0));
        break;
    case '7':
        d = min_(sd_seg(x, y, -0.23f, -0.37f, 0.24f, -0.37f),
                 sd_seg(x, y, 0.24f, -0.37f, -0.08f, 0.37f));
        break;
    case '8':
        d = min_(sd_ellipse_stroke(x, y + 0.18f, 0.19f, 0.18f),
                 sd_ellipse_stroke(x, y - 0.17f, 0.22f, 0.20f));
        break;
    case '9':
        d = sd_ellipse_stroke(x, y + 0.15f, 0.22f, 0.22f);
        d = min_(d, sd_seg(x, y, 0.22f, -0.14f, 0.20f, 0.12f));
        d = min_(d, sd_semi(x, y, -0.02f, 0.13f, 0.23f, 1));
        break;
    case ':':
        d = min_(sqrt_(x * x + (y + 0.16f) * (y + 0.16f)),
                 sqrt_(x * x + (y - 0.16f) * (y - 0.16f))) - 0.045f;
        if (d < 0.0f) d = 0.0f;
        break;
    case '-':
        d = sd_seg(x, y, -0.20f, 0.0f, 0.20f, 0.0f);
        break;
    case '+':
        d = min_(sd_seg(x, y, -0.21f, 0.0f, 0.21f, 0.0f),
                 sd_seg(x, y, 0.0f, -0.21f, 0.0f, 0.21f));
        break;
    case '!':
        d = min_(sd_seg(x, y, 0.0f, -0.37f, 0.0f, 0.14f),
                 max_(0.0f, sqrt_(x * x + (y - 0.33f) * (y - 0.33f)) - 0.035f));
        break;
    case '%':
        d = sd_seg(x, y, -0.22f, 0.35f, 0.22f, -0.35f);
        d = min_(d, sd_ellipse_stroke(x + 0.14f, y + 0.21f, 0.09f, 0.10f));
        d = min_(d, sd_ellipse_stroke(x - 0.14f, y - 0.21f, 0.09f, 0.10f));
        break;
    case 'A':
        d = min_(sd_seg(x, y, -0.24f, 0.37f, 0.0f, -0.37f),
                 min_(sd_seg(x, y, 0.0f, -0.37f, 0.24f, 0.37f),
                      sd_seg(x, y, -0.14f, 0.11f, 0.14f, 0.11f)));
        break;
    case 'B':
        d = min_(sd_seg(x, y, -0.20f, -0.37f, -0.20f, 0.37f),
                 min_(sd_seg(x, y, -0.20f, -0.37f, 0.04f, -0.37f),
                      sd_seg(x, y, -0.20f, -0.02f, 0.06f, -0.02f)));
        d = min_(d, sd_seg(x, y, -0.20f, 0.37f, 0.06f, 0.37f));
        d = min_(d, sd_semi(x, y, 0.04f, -0.195f, 0.175f, 3));
        d = min_(d, sd_semi(x, y, 0.06f, 0.175f, 0.195f, 3));
        break;
    case 'C':
        d = sd_semi(x, y, 0.04f, 0.0f, 0.25f, 2);
        d = min_(d, sd_seg(x, y, 0.04f, -0.25f, 0.21f, -0.29f));
        d = min_(d, sd_seg(x, y, 0.04f, 0.25f, 0.21f, 0.29f));
        break;
    case 'D':
        d = min_(sd_seg(x, y, -0.21f, -0.37f, -0.21f, 0.37f),
                 min_(sd_seg(x, y, -0.21f, -0.37f, -0.04f, -0.37f),
                      sd_seg(x, y, -0.21f, 0.37f, -0.04f, 0.37f)));
        d = min_(d, sd_semi(x, y, -0.04f, 0.0f, 0.31f, 3));
        break;
    case 'E':
        d = min_(sd_seg(x, y, -0.19f, -0.37f, -0.19f, 0.37f),
                 min_(sd_seg(x, y, -0.19f, -0.37f, 0.21f, -0.37f),
                      min_(sd_seg(x, y, -0.19f, -0.01f, 0.14f, -0.01f),
                           sd_seg(x, y, -0.19f, 0.37f, 0.21f, 0.37f))));
        break;
    case 'F':
        d = min_(sd_seg(x, y, -0.19f, -0.37f, -0.19f, 0.37f),
                 min_(sd_seg(x, y, -0.19f, -0.37f, 0.21f, -0.37f),
                      sd_seg(x, y, -0.19f, -0.01f, 0.14f, -0.01f)));
        break;
    case 'G':
        d = sd_semi(x, y, 0.03f, 0.0f, 0.28f, 2);
        d = min_(d, sd_seg(x, y, 0.03f, -0.28f, 0.21f, -0.26f));
        d = min_(d, sd_seg(x, y, 0.03f, 0.28f, 0.22f, 0.24f));
        d = min_(d, sd_seg(x, y, 0.22f, 0.24f, 0.22f, 0.04f));
        d = min_(d, sd_seg(x, y, 0.04f, 0.04f, 0.22f, 0.04f));
        break;
    case 'H':
        d = min_(sd_seg(x, y, -0.21f, -0.37f, -0.21f, 0.37f),
                 min_(sd_seg(x, y, 0.21f, -0.37f, 0.21f, 0.37f),
                      sd_seg(x, y, -0.21f, 0.0f, 0.21f, 0.0f)));
        break;
    case 'I':
        d = min_(sd_seg(x, y, 0.0f, -0.37f, 0.0f, 0.37f),
                 min_(sd_seg(x, y, -0.14f, -0.37f, 0.14f, -0.37f),
                      sd_seg(x, y, -0.14f, 0.37f, 0.14f, 0.37f)));
        break;
    case 'J':
        d = sd_seg(x, y, 0.14f, -0.37f, 0.14f, 0.17f);
        d = min_(d, sd_semi(x, y, -0.04f, 0.17f, 0.18f, 1));
        break;
    case 'K':
        d = min_(sd_seg(x, y, -0.19f, -0.37f, -0.19f, 0.37f),
                 min_(sd_seg(x, y, -0.17f, 0.03f, 0.21f, -0.37f),
                      sd_seg(x, y, -0.06f, -0.07f, 0.22f, 0.37f)));
        break;
    case 'L':
        d = min_(sd_seg(x, y, -0.18f, -0.37f, -0.18f, 0.37f),
                 sd_seg(x, y, -0.18f, 0.37f, 0.21f, 0.37f));
        break;
    case 'M':
        d = min_(sd_seg(x, y, -0.26f, 0.37f, -0.26f, -0.37f),
                 min_(sd_seg(x, y, -0.26f, -0.37f, 0.0f, 0.08f),
                      min_(sd_seg(x, y, 0.0f, 0.08f, 0.26f, -0.37f),
                           sd_seg(x, y, 0.26f, -0.37f, 0.26f, 0.37f))));
        break;
    case 'N':
        d = min_(sd_seg(x, y, -0.21f, 0.37f, -0.21f, -0.37f),
                 min_(sd_seg(x, y, -0.21f, -0.37f, 0.21f, 0.37f),
                      sd_seg(x, y, 0.21f, 0.37f, 0.21f, -0.37f)));
        break;
    case 'O':
        d = sd_ellipse_stroke(x, y, 0.26f, 0.37f);
        break;
    case 'P':
        d = min_(sd_seg(x, y, -0.19f, -0.37f, -0.19f, 0.37f),
                 sd_seg(x, y, -0.19f, -0.37f, 0.04f, -0.37f));
        d = min_(d, sd_seg(x, y, -0.19f, 0.02f, 0.04f, 0.02f));
        d = min_(d, sd_semi(x, y, 0.04f, -0.175f, 0.195f, 3));
        break;
    case 'Q':
        d = min_(sd_ellipse_stroke(x, y, 0.25f, 0.35f),
                 sd_seg(x, y, 0.06f, 0.16f, 0.26f, 0.39f));
        break;
    case 'R':
        d = min_(sd_seg(x, y, -0.19f, -0.37f, -0.19f, 0.37f),
                 sd_seg(x, y, -0.19f, -0.37f, 0.04f, -0.37f));
        d = min_(d, sd_seg(x, y, -0.19f, 0.01f, 0.04f, 0.01f));
        d = min_(d, sd_semi(x, y, 0.04f, -0.18f, 0.19f, 3));
        d = min_(d, sd_seg(x, y, 0.03f, 0.02f, 0.23f, 0.37f));
        break;
    case 'S':
        d = min_(sd_semi(x, y, 0.0f, -0.19f, 0.19f, 0),
                 sd_semi(x, y, 0.0f, -0.19f, 0.19f, 2));
        d = min_(d, sd_semi(x, y, 0.0f, 0.18f, 0.20f, 1));
        d = min_(d, sd_semi(x, y, 0.0f, 0.18f, 0.20f, 3));
        d = min_(d, sd_seg(x, y, 0.0f, -0.005f, 0.0f, -0.015f));
        break;
    case 'T':
        d = min_(sd_seg(x, y, -0.24f, -0.37f, 0.24f, -0.37f),
                 sd_seg(x, y, 0.0f, -0.37f, 0.0f, 0.37f));
        break;
    case 'U':
        d = min_(sd_seg(x, y, -0.21f, -0.37f, -0.21f, 0.14f),
                 sd_seg(x, y, 0.21f, -0.37f, 0.21f, 0.14f));
        d = min_(d, sd_semi(x, y, 0.0f, 0.14f, 0.21f, 1));
        break;
    case 'V':
        d = min_(sd_seg(x, y, -0.24f, -0.37f, 0.0f, 0.37f),
                 sd_seg(x, y, 0.0f, 0.37f, 0.24f, -0.37f));
        break;
    case 'W':
        d = min_(sd_seg(x, y, -0.28f, -0.37f, -0.15f, 0.37f),
                 min_(sd_seg(x, y, -0.15f, 0.37f, 0.0f, -0.06f),
                      min_(sd_seg(x, y, 0.0f, -0.06f, 0.15f, 0.37f),
                           sd_seg(x, y, 0.15f, 0.37f, 0.28f, -0.37f))));
        break;
    case 'X':
        d = min_(sd_seg(x, y, -0.22f, -0.37f, 0.22f, 0.37f),
                 sd_seg(x, y, 0.22f, -0.37f, -0.22f, 0.37f));
        break;
    case 'Y':
        d = min_(sd_seg(x, y, -0.23f, -0.37f, 0.0f, 0.02f),
                 min_(sd_seg(x, y, 0.23f, -0.37f, 0.0f, 0.02f),
                      sd_seg(x, y, 0.0f, 0.02f, 0.0f, 0.37f)));
        break;
    case 'Z':
        d = min_(sd_seg(x, y, -0.22f, -0.37f, 0.22f, -0.37f),
                 min_(sd_seg(x, y, 0.22f, -0.37f, -0.22f, 0.37f),
                      sd_seg(x, y, -0.22f, 0.37f, 0.22f, 0.37f)));
        break;
    default:
        break;
    }
    return d;
}

// Smooth coat-specific ornamental motif inside normalized [-1, +1]^2 box.
static float FACE_NOINLINE coat_motif_alpha(int motif, float ux, float uy, float phase)
{
    float r = sqrt_(ux * ux + uy * uy);
    if (r > 1.05f) return 0.0f;
    float d = 1.0f;
    switch (motif) {
    case 0: {  // Apricot: radiant sunlit sunburst
        float center = r - 0.38f;
        float rays = 1.0f;
        for (int k = 0; k < 8; k++) {
            float a = phase + k * (PI * 0.25f);
            rays = min_(rays, sd_seg(ux, uy, cos_(a) * 0.56f, sin_(a) * 0.56f, cos_(a) * 0.90f, sin_(a) * 0.90f) - 0.07f);
        }
        d = min_(center, rays);
        break;
    }
    case 1: {  // Midnight: crescent moon + tiny 4-point star
        float moon_out = sqrt_((ux + 0.12f) * (ux + 0.12f) + uy * uy) - 0.72f;
        float moon_cut = sqrt_((ux - 0.18f) * (ux - 0.18f) + (uy + 0.12f) * (uy + 0.12f)) - 0.58f;
        float moon = max_(moon_out, -moon_cut);
        float sx = ux - 0.44f, sy = uy + 0.34f;
        float st = min_(sd_seg(sx, sy, -0.24f, 0.0f, 0.24f, 0.0f), sd_seg(sx, sy, 0.0f, -0.24f, 0.0f, 0.24f)) - 0.06f;
        d = min_(moon, st);
        break;
    }
    case 2: {  // Blossom: 5-petal sakura bloom
        float pet = 1.0f;
        for (int k = 0; k < 5; k++) {
            float a = -PI * 0.5f + k * (2.0f * PI / 5.0f) + phase * 0.3f;
            float px = ux - cos_(a) * 0.44f, py = uy - sin_(a) * 0.44f;
            pet = min_(pet, sqrt_(px * px + py * py) - 0.32f);
        }
        d = max_(pet, -(r - 0.14f));
        break;
    }
    case 3: {  // Snow: 6-point crystal star
        float arms = 1.0f;
        for (int k = 0; k < 3; k++) {
            float a = k * (PI / 3.0f) + phase * 0.2f;
            float ca = cos_(a), sa = sin_(a);
            arms = min_(arms, sd_seg(ux, uy, -ca * 0.88f, -sa * 0.88f, ca * 0.88f, sa * 0.88f) - 0.075f);
        }
        d = min_(arms, r - 0.22f);
        break;
    }
    case 4: {  // Mint: twin botanical leaf
        float l1 = sd_seg(ux, uy, -0.55f, 0.50f, 0.45f, -0.45f) - 0.26f;
        float l2 = sd_seg(ux, uy, -0.45f, 0.45f, 0.0f, 0.52f) - 0.06f;
        float vein = sd_seg(ux, uy, -0.48f, 0.42f, 0.36f, -0.36f) - 0.045f;
        d = min_(max_(l1, -vein), l2);
        break;
    }
    default: {  // Rainbow: faceted prism diamond
        float ax = fabs_(ux), ay = fabs_(uy);
        d = (ax * 0.92f + ay * 0.72f) - 0.62f;
        break;
    }
    }
    return clamp_(0.5f - d * 5.2f, 0.0f, 1.0f);
}

// Time-of-day sky icon (dawn rising sun, day sun, dusk half-sun, night crescent + star).
static float FACE_NOINLINE tod_icon_alpha(int hour24, float ux, float uy)
{
    if (hour24 >= 5 && hour24 < 9) {  // Dawn: rising sun over horizon
        float sun = sqrt_(ux * ux + (uy - 0.14f) * (uy - 0.14f)) - 0.40f;
        if (uy > 0.22f) sun = 1.0f;
        float hor = sd_seg(ux, uy, -0.78f, 0.24f, 0.78f, 0.24f) - 0.08f;
        return clamp_(0.5f - min_(sun, hor) * 5.5f, 0.0f, 1.0f);
    }
    if (hour24 >= 9 && hour24 < 17) {  // Day: bright sun
        return coat_motif_alpha(0, ux, uy, 0.0f);
    }
    if (hour24 >= 17 && hour24 < 20) {  // Sunset: sinking half-sun + twin rays
        float sun = sqrt_(ux * ux + (uy - 0.22f) * (uy - 0.22f)) - 0.44f;
        if (uy > 0.28f) sun = 1.0f;
        float hor = sd_seg(ux, uy, -0.82f, 0.30f, 0.82f, 0.30f) - 0.085f;
        float dot = sqrt_(ux * ux + (uy + 0.56f) * (uy + 0.56f)) - 0.12f;
        return clamp_(0.5f - min_(min_(sun, hor), dot) * 5.5f, 0.0f, 1.0f);
    }
    return coat_motif_alpha(1, ux, uy, 0.0f);  // Night: crescent moon + star
}

static inline void blend_px(uint32_t *dst, uint32_t col, int alpha)
{
    if (alpha <= 0) return;
    if (alpha >= 256) { *dst = col; return; }
    uint32_t o = *dst, z = (uint32_t)alpha, n = 256u - z;
    uint32_t rb = col & 0xFF00FFu;
    int cg = (int)((col >> 8) & 255u);
    int og = (int)((o >> 8) & 255u);
    *dst = ((((o & 0xFF00FFu) * n + rb * z) >> 8) & 0xFF00FFu) |
           (((uint32_t)(og + (((cg - og) * (int)z) >> 8)) << 8) & 0x00FF00u);
}

// ---------------------------------------------------------------- Cat-Styled Collar Timepiece PSRAM Sprite Cache & Bezel Dots

#define PILL_MAX_W (240 * FACE_SCALE)
#define PILL_MAX_H (72 * FACE_SCALE)
typedef struct {
    uint8_t valid;
    int16_t x0, y0, w, h;
    uint16_t fade_256;
    int8_t mode, coat, compact, tod_bucket;
    uint8_t colon_q;
    uint32_t accent_a, accent_b;
    char txt[10];
    uint32_t rgb[PILL_MAX_H][PILL_MAX_W];
    uint8_t a[PILL_MAX_H][PILL_MAX_W];
} pill_cache_t;

FACE_FAR static pill_cache_t pill_cache;

typedef struct {
    float cx, cy, inv_r2;
    int16_t x0, x1, y0, y1;
    uint32_t col;
    uint16_t alpha256;
} bezel_dot_t;

FACE_FAR static bezel_dot_t bezel_dots[14];
static int n_bezel_dots;
static int16_t bezel_y0, bezel_y1;

static inline void pill_over(uint32_t *rgb_dst, uint8_t *a_dst, uint32_t src_col, float sa)
{
    if (sa <= 0.004f) return;
    float da = (float)(*a_dst) * (1.0f / 255.0f);
    float oa = sa + da * (1.0f - sa);
    if (oa <= 0.004f) return;
    float sr = (float)((src_col >> 16) & 255u);
    float sg = (float)((src_col >> 8) & 255u);
    float sb = (float)(src_col & 255u);
    float dr = (float)((*rgb_dst >> 16) & 255u);
    float dg = (float)((*rgb_dst >> 8) & 255u);
    float db = (float)(*rgb_dst & 255u);
    float inv = 1.0f / oa;
    float k = da * (1.0f - sa);
    uint32_t r = (uint32_t)clamp_((sr * sa + dr * k) * inv + 0.5f, 0.0f, 255.0f);
    uint32_t g = (uint32_t)clamp_((sg * sa + dg * k) * inv + 0.5f, 0.0f, 255.0f);
    uint32_t b = (uint32_t)clamp_((sb * sa + db * k) * inv + 0.5f, 0.0f, 255.0f);
    *rgb_dst = roomy((r << 16) | (g << 8) | b);
    *a_dst = (uint8_t)clamp_(oa * 255.0f + 0.5f, 0.0f, 255.0f);
}

static void FACE_NOINLINE prepare_cat_timepiece(void)
{
    const coat_art_t *art = &coat_arts[(S.coat >= 0 && S.coat < FACE_COATS) ? S.coat : 0];

    // 1. Precompute 14-dot bezel clock constellation (0 sqrt_() per pixel during row sweep!).
    if (S.clock_show && S.timer_prog <= 0.001f && S.toast_t <= 0.001f && !S.connecting && S.expr != FACE_LISTENING) {
        const float r_pip = 171.0f * FACE_SCALE;
        const float pip_alpha = (S.expr == FACE_ASLEEP || S.clock_peek_t > 0.001f) ? 0.90f
                              : (S.speak > 0.05f ? 0.24f : 0.50f);
        const float cx_mid = W * 0.5f, cy_mid = H * 0.5f;
        const uint32_t c_tick = roomy(art->glow);
        const uint32_t c_hr = roomy(S.coat == 5 ? hsv_rgb(S.t * 0.22f, 0.85f, 1.0f) : art->rim_a);
        const uint32_t c_mn = roomy(between(S.coat == 5 ? hsv_rgb(S.t * 0.22f + 0.5f, 0.85f, 1.0f) : art->rim_b, 0xFFFFFF, 128));
        int16_t by0 = H, by1 = -1;
        int n = 0;
        for (int k = 0; k < 12; k++) {
            float ang = (float)k * (2.0f * PI / 12.0f) - PI * 0.5f;
            float cx = cx_mid + cos_(ang) * r_pip;
            float cy = cy_mid + sin_(ang) * r_pip;
            float rad = 2.6f * FACE_SCALE;
            bezel_dot_t *bd = &bezel_dots[n++];
            bd->cx = cx; bd->cy = cy; bd->inv_r2 = 1.0f / (rad * rad);
            bd->x0 = (int16_t)max_(0, (int)(cx - rad - 1.0f));
            bd->x1 = (int16_t)min_(W, (int)(cx + rad + 2.0f));
            bd->y0 = (int16_t)max_(0, (int)(cy - rad - 1.0f));
            bd->y1 = (int16_t)min_(H, (int)(cy + rad + 2.0f));
            bd->col = c_tick;
            bd->alpha256 = (uint16_t)(120.0f * pip_alpha);
            by0 = (int16_t)min_(by0, bd->y0);
            by1 = (int16_t)max_(by1, bd->y1);
        }
        // Hour pearl & Minute spark
        const float h_ang = ((float)(S.clock_h % 12) + (float)S.clock_m * (1.0f / 60.0f)) * (2.0f * PI / 12.0f) - PI * 0.5f;
        const float m_ang = (float)S.clock_m * (2.0f * PI / 60.0f) - PI * 0.5f;
        const float h_rad = 6.8f * FACE_SCALE, m_rad = 5.2f * FACE_SCALE;
        bezel_dot_t *hp = &bezel_dots[n++];
        hp->cx = cx_mid + cos_(h_ang) * r_pip; hp->cy = cy_mid + sin_(h_ang) * r_pip;
        hp->inv_r2 = 1.0f / (h_rad * h_rad);
        hp->x0 = (int16_t)max_(0, (int)(hp->cx - h_rad - 1.0f)); hp->x1 = (int16_t)min_(W, (int)(hp->cx + h_rad + 2.0f));
        hp->y0 = (int16_t)max_(0, (int)(hp->cy - h_rad - 1.0f)); hp->y1 = (int16_t)min_(H, (int)(hp->cy + h_rad + 2.0f));
        hp->col = c_hr; hp->alpha256 = (uint16_t)(245.0f * pip_alpha);
        by0 = (int16_t)min_(by0, hp->y0); by1 = (int16_t)max_(by1, hp->y1);

        bezel_dot_t *mp = &bezel_dots[n++];
        mp->cx = cx_mid + cos_(m_ang) * r_pip; mp->cy = cy_mid + sin_(m_ang) * r_pip;
        mp->inv_r2 = 1.0f / (m_rad * m_rad);
        mp->x0 = (int16_t)max_(0, (int)(mp->cx - m_rad - 1.0f)); mp->x1 = (int16_t)min_(W, (int)(mp->cx + m_rad + 2.0f));
        mp->y0 = (int16_t)max_(0, (int)(mp->cy - m_rad - 1.0f)); mp->y1 = (int16_t)min_(H, (int)(mp->cy + m_rad + 2.0f));
        mp->col = c_mn; mp->alpha256 = (uint16_t)(250.0f * pip_alpha);
        by0 = (int16_t)min_(by0, mp->y0); by1 = (int16_t)max_(by1, mp->y1);

        n_bezel_dots = n;
        bezel_y0 = by0;
        bezel_y1 = by1;
    } else {
        n_bezel_dots = 0;
    }

    // 2. Compute collar-timepiece display state & cache key.
    char txt[10] = { 0 };
    int mode = 0;  // 0=timer, 1=badge, 2=clock
    uint32_t accent_a = 0, accent_b = 0;
    float fade = 1.0f;
    int cy_logical = 294;
    int show_tod_icon = 0;
    int blink_colon = 0;
    const float rb_q = (float)((int)(S.t * 4.0f)) * 0.25f;
    accent_a = (S.coat == 5) ? hsv_rgb(rb_q * 0.25f, 0.85f, 1.0f) : art->rim_a;
    accent_b = (S.coat == 5) ? hsv_rgb(rb_q * 0.25f + 0.42f, 0.85f, 1.0f) : art->rim_b;

    if (S.timer_prog > 0.001f && S.timer_rem_sec > 0U) {
        mode = 0;
        const uint32_t rem = S.timer_rem_sec;
        int n = 0;
        if (rem <= 10U) {
            if (rem == 10U) { txt[n++] = '1'; txt[n++] = '0'; }
            else { txt[n++] = (char)('0' + rem); }
            accent_a = 0xFF6B4A;
            accent_b = 0xFFD166;
            fade = 0.88f + 0.12f * sin_(S.t * 10.0f);
        } else if (rem < 3600U) {
            uint32_t mm = rem / 60U, ss = rem % 60U;
            txt[n++] = (char)('0' + (mm / 10U) % 10U);
            txt[n++] = (char)('0' + (mm % 10U));
            txt[n++] = ':';
            txt[n++] = (char)('0' + (ss / 10U));
            txt[n++] = (char)('0' + (ss % 10U));
            blink_colon = 1;
        } else {
            uint32_t hh = rem / 3600U, mm = (rem % 3600U) / 60U;
            if (hh >= 10U) txt[n++] = (char)('0' + (hh / 10U) % 10U);
            txt[n++] = (char)('0' + (hh % 10U));
            txt[n++] = ':';
            txt[n++] = (char)('0' + (mm / 10U));
            txt[n++] = (char)('0' + (mm % 10U));
            blink_colon = 1;
        }
        txt[n] = '\0';
        cy_logical = 294;
    } else if (S.badge_t > 0.001f && S.badge[0]) {
        mode = 1;
        int i = 0;
        while (S.badge[i] && i < 8) { txt[i] = S.badge[i]; i++; }
        txt[i] = '\0';
        accent_a = S.badge_rgb;
        accent_b = between(S.badge_rgb, 0xFFFFFF, 85);
        fade = min_(1.0f, (S.badge_dur - S.badge_t) * 10.0f) * min_(1.0f, S.badge_t * 3.0f);
        cy_logical = 294;
    } else if (S.clock_show) {
        mode = 2;
        int h12 = S.clock_h % 12;
        if (h12 == 0) h12 = 12;
        int n = 0;
        if (h12 >= 10) txt[n++] = (char)('0' + (h12 / 10));
        txt[n++] = (char)('0' + (h12 % 10));
        txt[n++] = ':';
        txt[n++] = (char)('0' + (S.clock_m / 10));
        txt[n++] = (char)('0' + (S.clock_m % 10));
        txt[n] = '\0';
        show_tod_icon = 1;
        const int prominent = (S.expr == FACE_ASLEEP) || (S.clock_peek_t > 0.001f);
        if (prominent) {
            blink_colon = 1;
            cy_logical = 294;
            float peek_fade = (S.expr == FACE_ASLEEP) ? 1.0f
                : min_(1.0f, (S.clock_peek_dur - S.clock_peek_t) * 6.0f) * min_(1.0f, S.clock_peek_t * 2.5f);
            fade = peek_fade * (0.88f + 0.10f * sin_(S.t * 1.4f));
        } else {
            // Keep awake compact clock colon steady so PSRAM sprite re-rasterizes only 1x/minute!
            cy_logical = 316;
            fade = (S.speak > 0.05f) ? 0.34f : 0.78f;
        }
    } else {
        pill_cache.fade_256 = 0;
        return;
    }

    int len = 0;
    while (txt[len]) len++;
    if (len == 0) {
        pill_cache.fade_256 = 0;
        return;
    }
    const int is_awake_compact = (mode == 2 && cy_logical > 304);
    const int8_t tod_bucket = (mode == 2)
        ? (int8_t)((S.clock_h >= 5 && S.clock_h < 9) ? 0 : (S.clock_h >= 9 && S.clock_h < 17) ? 1 : (S.clock_h >= 17 && S.clock_h < 20) ? 2 : 3)
        : (int8_t)0;
    const uint8_t colon_q = blink_colon ? (uint8_t)(((int)(S.t * 1.5f)) & 1) : 1u;

    pill_cache.fade_256 = (uint16_t)clamp_(fade * 256.0f, 0.0f, 256.0f);

    int same = pill_cache.valid &&
               pill_cache.mode == (int8_t)mode &&
               pill_cache.coat == (int8_t)S.coat &&
               pill_cache.compact == (int8_t)is_awake_compact &&
               pill_cache.tod_bucket == tod_bucket &&
               pill_cache.colon_q == colon_q &&
               pill_cache.accent_a == accent_a &&
               pill_cache.accent_b == accent_b;
    if (same) {
        for (int i = 0; i <= len; i++) {
            if (pill_cache.txt[i] != txt[i]) { same = 0; break; }
        }
    }
    if (same) {
        return;  // Fast path: 0 SDF ops! Blit cached sprite in draw_cat_timepiece().
    }

    // Re-rasterize smooth AA frosted cat-ear collar charm ONCE into PSRAM cache.
    const float sc = (float)FACE_SCALE;
    const float char_h = (is_awake_compact ? 21.0f : (len <= 2 ? 32.0f : (len <= 5 ? 28.0f : 22.0f))) * sc;
    const float char_adv = char_h * 0.68f;
    float text_w = 0.0f;
    for (int i = 0; i < len; i++) text_w += (txt[i] == ':' ? char_h * 0.34f : char_adv);
    const float icon_sz = (is_awake_compact ? 14.0f : 18.0f) * sc;
    const float side_pad = (is_awake_compact ? 11.0f : 15.0f) * sc;
    const float icon_gap = (is_awake_compact ? 5.0f : 7.0f) * sc;
    const float pill_w = text_w + side_pad * 2.0f + icon_sz * 2.0f + icon_gap * 2.0f;
    const float pill_h = char_h + (is_awake_compact ? 12.0f : 18.0f) * sc;
    const float cy_p = (float)cy_logical * sc;
    const float cx_p = W * 0.5f;
    const float half_w = pill_w * 0.5f;
    const float rad = pill_h * 0.5f;
    const float ear_rise = (is_awake_compact ? 7.5f : 10.5f) * sc;

    int x0 = max_(0, (int)(cx_p - half_w - 3.0f * sc));
    int x1 = min_(W, (int)(cx_p + half_w + 3.0f * sc) + 1);
    int y0 = max_(0, (int)(cy_p - rad - ear_rise) - 2);
    int y1 = min_(H, (int)(cy_p + rad) + 3);
    int w = min_(PILL_MAX_W, x1 - x0);
    int h = min_(PILL_MAX_H, y1 - y0);

    pill_cache.x0 = (int16_t)x0;
    pill_cache.y0 = (int16_t)y0;
    pill_cache.w = (int16_t)w;
    pill_cache.h = (int16_t)h;
    pill_cache.mode = (int8_t)mode;
    pill_cache.coat = (int8_t)S.coat;
    pill_cache.compact = (int8_t)is_awake_compact;
    pill_cache.tod_bucket = tod_bucket;
    pill_cache.colon_q = colon_q;
    pill_cache.accent_a = accent_a;
    pill_cache.accent_b = accent_b;
    for (int i = 0; i <= len; i++) pill_cache.txt[i] = txt[i];
    pill_cache.valid = 1;

    uint32_t bg_top = art->glass_hi;
    uint32_t bg_bot = art->glass_bg;
    if (mode == 2) {
        if (tod_bucket == 0) bg_top = between(bg_top, 0xFF9F68, 70);
        else if (tod_bucket == 1) bg_top = between(bg_top, 0xFFE3A3, 45);
        else if (tod_bucket == 2) bg_top = between(bg_top, 0xD9468F, 65);
        else bg_top = between(bg_top, 0x1E296B, 80);
    }
    const float inner_lx = cx_p - half_w + rad;
    const float inner_rx = cx_p + half_w - rad;
    const float top_edge = cy_p - rad;
    const uint32_t text_col = art->text;
    const uint32_t glow_col = art->glow;
    const float tx_start = cx_p - text_w * 0.5f;
    const float left_icon_x = cx_p - half_w + side_pad + icon_sz * 0.5f;
    const float right_icon_x = cx_p + half_w - side_pad - icon_sz * 0.5f;
    const float icon_inv = 2.0f / max_(icon_sz, 1.0f);
    const float stroke_r = (len <= 2 ? 0.072f : 0.068f);
    const float aa_px = 1.0f / max_(char_h, 1.0f);
    const int motif = art->motif;
    const float border_w = 2.1f * sc;
    const float colon_a_f = colon_q ? 1.0f : 0.55f;
    const float base_op = is_awake_compact ? (236.0f / 255.0f) : (224.0f / 255.0f);

    for (int ry = 0; ry < h; ry++) {
        const float py = (float)(y0 + ry) + 0.5f;
        const float dy_p = py - cy_p;
        const int vq = (int)(clamp_((py - top_edge) / max_(pill_h, 1.0f), 0.0f, 1.0f) * 256.0f);
        const uint32_t glass_row = between(bg_top, bg_bot, vq);
        const float gloss_band = clamp_(1.0f - (py - top_edge) / max_(pill_h * 0.48f, 1.0f), 0.0f, 1.0f);

        for (int rx = 0; rx < w; rx++) {
            pill_cache.rgb[ry][rx] = 0;
            pill_cache.a[ry][rx] = 0;
            const float px = (float)(x0 + rx) + 0.5f;
            float dx_cap = px < inner_lx ? (px - inner_lx) : (px > inner_rx ? (px - inner_rx) : 0.0f);
            float sd_pill = sqrt_(dx_cap * dx_cap + dy_p * dy_p) - rad;

            float eax = fabs_(px - cx_p);
            float sd_ears = 10.0f;
            if (eax < 24.0f * sc && py < top_edge + 6.0f * sc) {
                float ex = eax - 12.0f * sc;
                float base_y = top_edge + 2.5f * sc;
                float h_ear = max_(0.0f, base_y - py);
                float half_w_at_y = max_(0.0f, (1.0f - h_ear / ear_rise) * 7.8f * sc);
                if (py <= base_y && h_ear <= ear_rise + 1.5f * sc) {
                    sd_ears = fabs_(ex) - half_w_at_y;
                    if (h_ear > ear_rise) sd_ears = max_(sd_ears, h_ear - ear_rise);
                    sd_ears -= 0.8f * sc;
                }
            }
            float sd = min_(sd_pill, sd_ears);
            if (sd > 1.5f * sc) continue;
            float cov = clamp_(0.5f - sd / (1.15f * sc), 0.0f, 1.0f);
            if (cov <= 0.005f) continue;

            const int hx = (int)(clamp_((px - (cx_p - half_w)) / max_(pill_w, 1.0f), 0.0f, 1.0f) * 256.0f);
            const uint32_t rim_c = between(accent_a, accent_b, hx);
            uint32_t col = glass_row;
            if (gloss_band > 0.01f && sd < -border_w) {
                col = between(col, 0xFFFFFF, (int)(gloss_band * 40.0f));
            }
            pill_over(&pill_cache.rgb[ry][rx], &pill_cache.a[ry][rx], col, base_op * cov);

            if (sd > -border_w - 1.2f * sc) {
                float rim_m = clamp_(1.0f - fabs_(sd + border_w * 0.5f) / (border_w * 0.72f + 0.8f * sc), 0.0f, 1.0f);
                pill_over(&pill_cache.rgb[ry][rx], &pill_cache.a[ry][rx], rim_c, (246.0f / 255.0f) * rim_m * cov);
            }
            if (sd < -border_w * 0.6f) {
                float ly = (py - cy_p) * icon_inv;
                if (fabs_(ly) <= 1.05f) {
                    float lx = (px - left_icon_x) * icon_inv;
                    if (fabs_(lx) <= 1.05f) {
                        float ma = show_tod_icon ? tod_icon_alpha(S.clock_h, lx, ly) : coat_motif_alpha(motif, lx, ly, 0.0f);
                        if (ma > 0.02f) pill_over(&pill_cache.rgb[ry][rx], &pill_cache.a[ry][rx], rim_c, (245.0f / 255.0f) * ma);
                    }
                    float rx_i = (px - right_icon_x) * icon_inv;
                    if (fabs_(rx_i) <= 1.05f) {
                        float ma = coat_motif_alpha(motif, rx_i, ly, 0.0f);
                        if (ma > 0.02f) pill_over(&pill_cache.rgb[ry][rx], &pill_cache.a[ry][rx], glow_col, (225.0f / 255.0f) * ma);
                    }
                }
            }
            if (px >= tx_start - 2.0f * sc && px < tx_start + text_w + 2.0f * sc && fabs_(dy_p) <= char_h * 0.58f) {
                float cx_cur = tx_start;
                for (int ci = 0; ci < len; ci++) {
                    float cw = (txt[ci] == ':' ? char_h * 0.34f : char_adv);
                    if (px >= cx_cur && px < cx_cur + cw) {
                        char ch = txt[ci];
                        if (ch != ' ') {
                            float ux = (px - (cx_cur + cw * 0.5f)) / char_h;
                            float uy = dy_p / char_h;
                            float cd = sdf_char_dist(ch, ux, uy);
                            float ca = clamp_((stroke_r - cd) / (aa_px * 1.45f) + 0.5f, 0.0f, 1.0f);
                            if (ca > 0.01f) {
                                pill_over(&pill_cache.rgb[ry][rx], &pill_cache.a[ry][rx], text_col,
                                          ca * (ch == ':' ? colon_a_f : 1.0f));
                            }
                        }
                        break;
                    }
                    cx_cur += cw;
                }
            }
        }
    }
}

// Fast pure-integer blit of the cached collar timepiece sprite (0 float ops, 0 sqrt_, 0 SDF calls!).
static void FACE_NOINLINE draw_cat_timepiece(uint32_t *row, int y, int from, int to)
{
    if (!pill_cache.valid || pill_cache.fade_256 == 0) return;
    int ry = y - pill_cache.y0;
    if (ry < 0 || ry >= pill_cache.h) return;
    int xl = max_(from, (int)pill_cache.x0);
    int xr = min_(to, (int)(pill_cache.x0 + pill_cache.w));
    if (xl >= xr) return;
    const uint32_t *src_rgb = pill_cache.rgb[ry];
    const uint8_t *src_a = pill_cache.a[ry];
    const uint32_t f256 = pill_cache.fade_256;
    const int x0 = pill_cache.x0;
    for (int x = xl; x < xr; x++) {
        int rx = x - x0;
        int a = (int)(((uint32_t)src_a[rx] * f256) >> 8);
        if (a > 0) blend_px(&row[x], src_rgb[rx], a);
    }
}

// ---------------------------------------------------------------- True 3D Polyhedron Dice Engine (PSRAM frame buffer)

typedef struct { float x, y, z; } v3_t;

typedef struct {
    float nx, ny, c;  // inward unit normal & offset: nx*x + ny*y + c >= 0 means inside face
} edge2_t;

typedef struct {
    uint8_t nverts;
    uint8_t face_id;
    int16_t y0, y1;
    edge2_t e[5];
    uint32_t fill, edge_col;
    float cx, cy, nz;
    float ux, uy, vx, vy;  // projected face tangent basis (for 3D d6 pips!)
    float pip_scale;
} proj_face_t;

#define DICE_LBL_SZ 48
FACE_FAR static uint8_t dice_lbl_a[2][DICE_LBL_SZ * DICE_LBL_SZ];
FACE_FAR static uint8_t dice_lbl_shd[2][DICE_LBL_SZ * DICE_LBL_SZ];
static char dice_lbl_key[2][5];

static void FACE_NOINLINE dice_cache_label(int di, const char *lbl, int llen)
{
    int same = (di >= 0 && di < 2);
    if (!same) return;
    for (int i = 0; i <= llen; i++) {
        if (dice_lbl_key[di][i] != lbl[i]) { same = 0; break; }
    }
    if (same) return;
    for (int i = 0; i <= llen; i++) dice_lbl_key[di][i] = lbl[i];
    if (llen <= 0) return;

    const float inv_sz = 1.0f / (float)DICE_LBL_SZ;
    for (int r = 0; r < DICE_LBL_SZ; r++) {
        float uy = ((float)r + 0.5f) * inv_sz * 1.10f - 0.55f;
        for (int c = 0; c < DICE_LBL_SZ; c++) {
            float fx = ((float)c + 0.5f) * inv_sz;
            int ci = (int)(fx * (float)llen);
            if (ci >= llen) ci = llen - 1;
            float ux = (fx * (float)llen - ((float)ci + 0.5f)) * 0.66f;
            float cd = sdf_char_dist(lbl[ci], ux, uy);
            float ca = clamp_((0.088f - cd) * 14.0f + 0.5f, 0.0f, 1.0f);
            float sh = clamp_((0.125f - cd) * 12.0f + 0.5f, 0.0f, 1.0f);
            dice_lbl_a[di][r * DICE_LBL_SZ + c] = (uint8_t)(ca * 248.0f);
            dice_lbl_shd[di][r * DICE_LBL_SZ + c] = (uint8_t)(sh * 95.0f);
        }
    }
}

typedef struct {
    uint8_t active, is_coin, shape_kind;
    int value, sides;
    float x, y, z, scale, alpha;
    float shadow_x, shadow_y, shadow_rx, shadow_ry;
    float m[9];  // current rotation matrix
    int nfaces, best_face;
    int16_t y0, y1;
    proj_face_t faces[12];
} die_frame_t;

typedef struct {
    uint8_t active, crit_high, crit_low;
    int16_t y0, y1;
    die_frame_t die[2];
} dice_frame_t;

FACE_FAR static dice_frame_t dice_frame;

// Unit polyhedra tables (Flash const) + runtime dual generation for d12 dodecahedron!
static const v3_t D4_V[4] = {
    {  0.57735f,  0.57735f,  0.57735f }, {  0.57735f, -0.57735f, -0.57735f },
    { -0.57735f,  0.57735f, -0.57735f }, { -0.57735f, -0.57735f,  0.57735f },
};
static const uint8_t D4_F[4][3] = {
    { 0, 1, 2 }, { 0, 3, 1 }, { 0, 2, 3 }, { 1, 3, 2 },
};

static const v3_t D6_V[8] = {
    { -0.57735f, -0.57735f,  0.57735f }, {  0.57735f, -0.57735f,  0.57735f },
    {  0.57735f,  0.57735f,  0.57735f }, { -0.57735f,  0.57735f,  0.57735f },
    { -0.57735f, -0.57735f, -0.57735f }, {  0.57735f, -0.57735f, -0.57735f },
    {  0.57735f,  0.57735f, -0.57735f }, { -0.57735f,  0.57735f, -0.57735f },
};
static const uint8_t D6_F[6][4] = {
    { 0, 1, 2, 3 },  // Face 0: +Z (winning pip face)
    { 5, 4, 7, 6 },  // Face 1: -Z
    { 1, 5, 6, 2 },  // Face 2: +X
    { 4, 0, 3, 7 },  // Face 3: -X
    { 3, 2, 6, 7 },  // Face 4: +Y
    { 4, 5, 1, 0 },  // Face 5: -Y
};

static const v3_t D8_V[6] = {
    {  1.0f,  0.0f,  0.0f }, { -1.0f,  0.0f,  0.0f },
    {  0.0f,  1.0f,  0.0f }, {  0.0f, -1.0f,  0.0f },
    {  0.0f,  0.0f,  1.0f }, {  0.0f,  0.0f, -1.0f },
};
static const uint8_t D8_F[8][3] = {
    { 0, 2, 4 }, { 2, 1, 4 }, { 1, 3, 4 }, { 3, 0, 4 },
    { 2, 0, 5 }, { 1, 2, 5 }, { 3, 1, 5 }, { 0, 3, 5 },
};

// Golden icosahedron (phi = 1.618034, normalized by 1/sqrt(1 + phi^2) = 0.525731, 0.850651).
#define ICO_A 0.5257311f
#define ICO_B 0.8506508f
static const v3_t D20_V[12] = {
    { -ICO_A,  ICO_B, 0.0f }, {  ICO_A,  ICO_B, 0.0f }, { -ICO_A, -ICO_B, 0.0f }, {  ICO_A, -ICO_B, 0.0f },
    { 0.0f, -ICO_A,  ICO_B }, { 0.0f,  ICO_A,  ICO_B }, { 0.0f, -ICO_A, -ICO_B }, { 0.0f,  ICO_A, -ICO_B },
    {  ICO_B, 0.0f, -ICO_A }, {  ICO_B, 0.0f,  ICO_A }, { -ICO_B, 0.0f, -ICO_A }, { -ICO_B, 0.0f,  ICO_A },
};
static const uint8_t D20_F[20][3] = {
    { 0, 11,  5 }, { 0,  5,  1 }, { 0,  1,  7 }, { 0,  7, 10 }, { 0, 10, 11 },
    { 1,  5,  9 }, { 5, 11,  4 }, { 11, 10, 2 }, { 10, 7,  6 }, { 7,  1,  8 },
    { 3,  9,  4 }, { 3,  4,  2 }, { 3,  2,  6 }, { 3,  6,  8 }, { 3,  8,  9 },
    { 4,  9,  5 }, { 2,  4, 11 }, { 6,  2, 10 }, { 8,  6,  7 }, { 9,  8,  1 },
};

FACE_FAR static v3_t d10_v[12];
FACE_FAR static uint8_t d10_f[10][4];
FACE_FAR static v3_t d12_v[20];
FACE_FAR static uint8_t d12_f[12][5];
static uint8_t dice_meshes_ready = 0;

static inline v3_t v3_sub(v3_t a, v3_t b) { return (v3_t){ a.x - b.x, a.y - b.y, a.z - b.z }; }
static inline v3_t v3_cross(v3_t a, v3_t b) { return (v3_t){ a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
static inline float v3_dot(v3_t a, v3_t b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline v3_t v3_norm(v3_t a) {
    float l = sqrt_(a.x * a.x + a.y * a.y + a.z * a.z);
    if (l < 1e-6f) return (v3_t){ 0.0f, 0.0f, 1.0f };
    float inv = 1.0f / l;
    return (v3_t){ a.x * inv, a.y * inv, a.z * inv };
}

static void FACE_NOINLINE dice_ensure_meshes(void)
{
    if (dice_meshes_ready) return;
    dice_meshes_ready = 1;

    // Build exact planar pentagonal trapezohedron (d10 / d100).
    d10_v[0] = (v3_t){ 0.0f, 0.0f,  1.0f };
    d10_v[1] = (v3_t){ 0.0f, 0.0f, -1.0f };
    for (int k = 0; k < 5; k++) {
        float au = (2.0f * PI * k) / 5.0f;
        float al = au + PI / 5.0f;
        d10_v[2 + k] = v3_norm((v3_t){ cos_(au) * 0.994f, sin_(au) * 0.994f,  0.106f });
        d10_v[7 + k] = v3_norm((v3_t){ cos_(al) * 0.994f, sin_(al) * 0.994f, -0.106f });
    }
    for (int k = 0; k < 5; k++) {
        int kn = (k + 1) % 5;
        d10_f[k][0] = 0;
        d10_f[k][1] = (uint8_t)(2 + k);
        d10_f[k][2] = (uint8_t)(7 + k);
        d10_f[k][3] = (uint8_t)(2 + kn);
        d10_f[5 + k][0] = 1;
        d10_f[5 + k][1] = (uint8_t)(7 + kn);
        d10_f[5 + k][2] = (uint8_t)(2 + kn);
        d10_f[5 + k][3] = (uint8_t)(7 + k);
    }

    // Build exact dodecahedron as the mathematical dual of the icosahedron!
    for (int f = 0; f < 20; f++) {
        v3_t a = D20_V[D20_F[f][0]], b = D20_V[D20_F[f][1]], c = D20_V[D20_F[f][2]];
        d12_v[f] = v3_norm((v3_t){ a.x + b.x + c.x, a.y + b.y + c.y, a.z + b.z + c.z });
    }
    for (int v_idx = 0; v_idx < 12; v_idx++) {
        int found[5] = { 0 };
        int cnt = 0;
        for (int f = 0; f < 20 && cnt < 5; f++) {
            if (D20_F[f][0] == v_idx || D20_F[f][1] == v_idx || D20_F[f][2] == v_idx) {
                found[cnt++] = f;
            }
        }
        v3_t n = v3_norm(D20_V[v_idx]);
        v3_t up = fabs_(n.y) < 0.9f ? (v3_t){ 0.0f, 1.0f, 0.0f } : (v3_t){ 1.0f, 0.0f, 0.0f };
        v3_t rx = v3_norm(v3_cross(up, n));
        v3_t ry = v3_cross(n, rx);
        float ang[5];
        for (int i = 0; i < 5; i++) {
            v3_t p = d12_v[found[i]];
            float dx = v3_dot(p, rx), dy = v3_dot(p, ry);
            // Order cyclically via exact quadrant + slope (zero atan2).
            ang[i] = rim_turn(dx, -dy);
        }
        for (int i = 1; i < 5; i++) {
            float ak = ang[i]; int fk = found[i]; int j = i;
            while (j > 0 && ang[j - 1] > ak) { ang[j] = ang[j - 1]; found[j] = found[j - 1]; j--; }
            ang[j] = ak; found[j] = fk;
        }
        for (int i = 0; i < 5; i++) d12_f[v_idx][i] = (uint8_t)found[i];
    }
}

static void FACE_NOINLINE dice_get_mesh(uint8_t kind, const v3_t **verts, const uint8_t **faces, int *nfaces, int *fverts)
{
    dice_ensure_meshes();
    switch (kind) {
    case 1: *verts = D4_V;  *faces = &D4_F[0][0];  *nfaces = 4;  *fverts = 3; break;
    case 2: *verts = D6_V;  *faces = &D6_F[0][0];  *nfaces = 6;  *fverts = 4; break;
    case 3: *verts = D8_V;  *faces = &D8_F[0][0];  *nfaces = 8;  *fverts = 3; break;
    case 4: *verts = d10_v; *faces = &d10_f[0][0]; *nfaces = 10; *fverts = 4; break;
    case 5: *verts = d12_v; *faces = &d12_f[0][0]; *nfaces = 12; *fverts = 5; break;
    default:*verts = D20_V; *faces = &D20_F[0][0]; *nfaces = 20; *fverts = 3; break;
    }
}

static void FACE_NOINLINE dice_compute_land_quat(uint8_t shape_kind, float out_q[4])
{
    if (shape_kind == 0) {
        out_q[0] = 1.0f; out_q[1] = out_q[2] = out_q[3] = 0.0f;
        return;
    }
    const v3_t *verts = 0;
    const uint8_t *faces = 0;
    int nf = 0, fv = 3;
    dice_get_mesh(shape_kind, &verts, &faces, &nf, &fv);

    v3_t cen = { 0, 0, 0 };
    for (int i = 0; i < fv; i++) {
        v3_t p = verts[faces[i]];
        cen.x += p.x; cen.y += p.y; cen.z += p.z;
    }
    v3_t n = v3_norm(v3_cross(v3_sub(verts[faces[1]], verts[faces[0]]),
                              v3_sub(verts[faces[2]], verts[faces[0]])));
    if (v3_dot(n, cen) < 0.0f) { n.x = -n.x; n.y = -n.y; n.z = -n.z; }

    // Align Face 0 outward normal -> (0, 0, +1) and keep vertex 0 upright along -Y on screen!
    v3_t top_dir = v3_sub(verts[faces[0]], (v3_t){ cen.x / fv, cen.y / fv, cen.z / fv });
    float dn = v3_dot(top_dir, n);
    top_dir.x -= dn * n.x; top_dir.y -= dn * n.y; top_dir.z -= dn * n.z;
    v3_t u_up = v3_norm(top_dir);
    v3_t u_down = { -u_up.x, -u_up.y, -u_up.z };
    v3_t u_right = v3_norm(v3_cross(u_down, n));
    if (shape_kind == 2) {  // d6 square upright
        u_right = (v3_t){ 1.0f, 0.0f, 0.0f };
        u_down  = (v3_t){ 0.0f, 1.0f, 0.0f };
        n       = (v3_t){ 0.0f, 0.0f, 1.0f };
    }
    float r[9] = {
        u_right.x, u_right.y, u_right.z,
        u_down.x,  u_down.y,  u_down.z,
        n.x,       n.y,       n.z,
    };
    q_from_mat(r, out_q);
}

static inline v3_t m3_mul(const float m[9], v3_t p)
{
    return (v3_t){
        m[0] * p.x + m[1] * p.y + m[2] * p.z,
        m[3] * p.x + m[4] * p.y + m[5] * p.z,
        m[6] * p.x + m[7] * p.y + m[8] * p.z,
    };
}

static void FACE_NOINLINE prepare_dice_3d(void)
{
    if (!S.dice.active) {
        dice_frame.active = 0;
        return;
    }
    const dice_state_t *d = &S.dice;
    const coat_art_t *art = &coat_arts[(S.coat >= 0 && S.coat < FACE_COATS) ? S.coat : 0];
    const float sc = (float)FACE_SCALE;
    const float total_dur = d->roll_dur + d->hold_dur + d->fade_dur;
    float fade = 1.0f;
    if (d->t > d->roll_dur + d->hold_dur) {
        fade = clamp_((total_dur - d->t) / max_(d->fade_dur, 0.05f), 0.0f, 1.0f);
    }

    uint32_t base_col = art->die_base;
    uint32_t hi_col = art->die_hi;
    uint32_t edge_col = art->die_edge;
    if (S.coat == 5) {
        base_col = between(hsv_rgb(S.t * 0.25f, 0.28f, 1.0f), 0xFFFFFF, 70);
        hi_col = hsv_rgb(S.t * 0.25f + 0.18f, 0.72f, 1.0f);
        edge_col = hsv_rgb(S.t * 0.25f + 0.55f, 0.85f, 1.0f);
    }
    if (d->crit_high && d->t >= d->roll_dur) {
        base_col = 0xFFF3B0;
        hi_col = 0xFFD60A;
        edge_col = 0xFF9F1C;
    } else if (d->crit_low && d->t >= d->roll_dur) {
        base_col = 0x4A1822;
        hi_col = 0xE63946;
        edge_col = 0xFF8FA3;
    }

    dice_frame.active = 1;
    dice_frame.crit_high = d->crit_high;
    dice_frame.crit_low = d->crit_low;
    int all_y0 = H, all_y1 = -1;
    const int nd = d->two_dice ? 2 : 1;

    for (int di = 0; di < 2; di++) {
        die_frame_t *df = &dice_frame.die[di];
        if (di >= nd) { df->active = 0; continue; }
        const die_body_t *b = &d->body[di];
        df->active = 1;
        df->is_coin = d->is_coin;
        df->shape_kind = d->shape_kind;
        df->sides = d->sides;
        df->x = b->x * sc;
        df->y = (b->y - b->z * 0.55f) * sc;
        df->z = b->z;
        const float base_rad = (d->two_dice ? 46.0f : 62.0f) * sc;
        const float zoom = 1.0f + b->z * 0.0042f;
        const float sq = 1.0f - b->squash * 0.22f;
        df->scale = base_rad * zoom * sq;
        df->alpha = fade;
        df->shadow_x = (b->x + b->z * 0.22f + 6.0f) * sc;
        df->shadow_y = (b->y + base_rad * 0.68f / sc) * sc;
        df->shadow_rx = base_rad * (0.78f + b->z * 0.004f);
        df->shadow_ry = base_rad * 0.26f;
        q_to_mat(b->q, df->m);

        // Compute displayed value: chaotic scramble while tumbling, locked true value on settle!
        if (d->t >= d->roll_dur - 0.14f) {
            df->value = b->value;
        } else if (d->is_percentile) {
            int s = (int)((b->scramble + (uint32_t)(d->t * 11.0f)) % 10u);
            df->value = (di == 0) ? (s * 10) : s;
        } else if (d->sides > 0) {
            df->value = 1 + (int)((b->scramble + (uint32_t)(d->t * 13.0f)) % (uint32_t)d->sides);
        } else {
            df->value = b->value;
        }

        int dy0 = (int)(df->y - df->scale * 1.45f) - 2;
        int dy1 = (int)(df->shadow_y + df->shadow_ry + 4.0f);
        if (d->crit_high) { dy0 = min_(dy0, (int)(df->y - df->scale * 1.8f)); dy1 = max_(dy1, (int)(df->y + df->scale * 1.8f)); }
        df->y0 = (int16_t)clamp_(dy0, 0, H);
        df->y1 = (int16_t)clamp_(dy1, 0, H);
        all_y0 = min_(all_y0, df->y0);
        all_y1 = max_(all_y1, df->y1);

        if (d->is_coin) {
            df->nfaces = 0;
            continue;
        }

        const v3_t *verts = 0;
        const uint8_t *faces = 0;
        int nf = 0, fv = 3;
        dice_get_mesh(d->shape_kind, &verts, &faces, &nf, &fv);
        int out_nf = 0;
        int best_idx = -1;
        float best_nz = -1.0f;

        const float dist = 4.6f;
        const v3_t lkey = v3_norm((v3_t){ -0.45f, -0.62f, 0.64f });
        const v3_t lrim = v3_norm((v3_t){  0.55f,  0.40f, 0.73f });

        for (int f = 0; f < nf && out_nf < 12; f++) {
            v3_t rv[5];
            v3_t cen = { 0, 0, 0 };
            for (int i = 0; i < fv; i++) {
                rv[i] = m3_mul(df->m, verts[faces[f * fv + i]]);
                cen.x += rv[i].x; cen.y += rv[i].y; cen.z += rv[i].z;
            }
            cen.x /= fv; cen.y /= fv; cen.z /= fv;
            v3_t fn = v3_norm(v3_cross(v3_sub(rv[1], rv[0]), v3_sub(rv[2], rv[0])));
            if (v3_dot(fn, cen) < 0.0f) {
                fn.x = -fn.x; fn.y = -fn.y; fn.z = -fn.z;
                for (int i = 0; i < fv / 2; i++) {
                    v3_t tmp = rv[i]; rv[i] = rv[fv - 1 - i]; rv[fv - 1 - i] = tmp;
                }
            }
            if (fn.z <= 0.015f) continue;  // back-face cull

            float sx[5], sy[5];
            float pcx = 0.0f, pcy = 0.0f;
            float fmin_y = 1e6f, fmax_y = -1e6f;
            for (int i = 0; i < fv; i++) {
                float pscale = dist / max_(1.2f, dist - rv[i].z);
                sx[i] = df->x + rv[i].x * df->scale * pscale;
                sy[i] = df->y + rv[i].y * df->scale * pscale;
                pcx += sx[i]; pcy += sy[i];
                if (sy[i] < fmin_y) fmin_y = sy[i];
                if (sy[i] > fmax_y) fmax_y = sy[i];
            }
            pcx /= fv; pcy /= fv;

            proj_face_t *pf = &df->faces[out_nf];
            pf->nverts = (uint8_t)fv;
            pf->face_id = (uint8_t)f;
            pf->y0 = (int16_t)clamp_(fmin_y - 2.0f, 0.0f, (float)H);
            pf->y1 = (int16_t)clamp_(fmax_y + 2.0f, 0.0f, (float)H);
            pf->cx = pcx;
            pf->cy = pcy;
            pf->nz = fn.z;

            // Compute inward unit edge normals for AA bevel rendering.
            for (int i = 0; i < fv; i++) {
                int j = (i + 1) % fv;
                float ex = sx[j] - sx[i], ey = sy[j] - sy[i];
                float el = sqrt_(ex * ex + ey * ey);
                if (el < 1e-4f) el = 1e-4f;
                float nx = -ey / el, ny = ex / el;
                float c = -(nx * sx[i] + ny * sy[i]);
                if (nx * pcx + ny * pcy + c < 0.0f) { nx = -nx; ny = -ny; c = -c; }
                pf->e[i] = (edge2_t){ nx, ny, c };
            }

            // Projected tangent basis for 3D d6 pips (mapped cleanly in face plane!).
            if (d->shape_kind == 2) {
                float psc_c = dist / max_(1.2f, dist - cen.z);
                v3_t u3 = v3_norm(v3_sub(rv[1], rv[0]));
                v3_t v3b = v3_norm(v3_sub(rv[3], rv[0]));
                float half_s = 0.57735f * df->scale * psc_c;
                pf->ux = u3.x * half_s; pf->uy = u3.y * half_s;
                pf->vx = v3b.x * half_s; pf->vy = v3b.y * half_s;
                pf->pip_scale = 0.14f * df->scale * psc_c;
            }

            // Diffuse + rim + glossy specular shading
            float ndl = max_(0.0f, v3_dot(fn, lkey));
            float rim_l = max_(0.0f, v3_dot(fn, lrim));
            v3_t hv = v3_norm((v3_t){ lkey.x, lkey.y, lkey.z + 1.0f });
            float spec = max_(0.0f, v3_dot(fn, hv));
            spec = spec * spec; spec = spec * spec;
            uint32_t fc = between(base_col, hi_col, (int)(clamp_(0.18f + (1.0f - ndl) * 0.72f, 0.0f, 1.0f) * 256.0f));
            fc = between(fc, 0x090C14, (int)(clamp_(0.55f - ndl * 0.65f - rim_l * 0.25f, 0.0f, 0.58f) * 256.0f));
            fc = between(fc, 0xFFFFFF, (int)(clamp_(spec * 0.55f + (f == 0 ? 0.08f : 0.0f), 0.0f, 0.68f) * 256.0f));
            pf->fill = roomy(fc);
            pf->edge_col = roomy(edge_col);

            if (fn.z > best_nz) { best_nz = fn.z; best_idx = out_nf; }
            out_nf++;
        }
        df->nfaces = out_nf;
        df->best_face = best_idx;

        if (!d->is_coin && d->shape_kind != 2 && best_idx >= 0) {
            char label[5] = { 0 };
            int llen = 0;
            if (df->sides == 100 || d->is_percentile) {
                if (di == 0 && df->value == 0) { label[0] = '0'; label[1] = '0'; llen = 2; }
                else if (df->value >= 10) { label[0] = (char)('0' + (df->value / 10)); label[1] = (char)('0' + (df->value % 10)); llen = 2; }
                else { label[0] = (char)('0' + df->value); llen = 1; }
            } else {
                int v = df->value;
                if (v < 0) v = -v;
                if (v >= 100) { label[llen++] = (char)('0' + (v / 100) % 10); label[llen++] = (char)('0' + (v / 10) % 10); label[llen++] = (char)('0' + v % 10); }
                else if (v >= 10) { label[llen++] = (char)('0' + (v / 10)); label[llen++] = (char)('0' + v % 10); }
                else { label[llen++] = (char)('0' + v); }
            }
            dice_cache_label(di, label, llen);
        }
    }
    dice_frame.y0 = (int16_t)all_y0;
    dice_frame.y1 = (int16_t)all_y1;
}

// Zero-sqrt_ 3D-projected recessed pip alpha for a d6 face (1..6, opposite faces sum to 7!).
static float FACE_NOINLINE d6_pip_alpha(const proj_face_t *pf, int pips, float px, float py)
{
    static const int8_t LAYOUT[6][6][2] = {
        { { 0, 0} },                                                          // 1
        { {-1,-1}, { 1, 1} },                                                 // 2
        { {-1,-1}, { 0, 0}, { 1, 1} },                                        // 3
        { {-1,-1}, { 1,-1}, {-1, 1}, { 1, 1} },                               // 4
        { {-1,-1}, { 1,-1}, { 0, 0}, {-1, 1}, { 1, 1} },                      // 5
        { {-1,-1}, { 1,-1}, {-1, 0}, { 1, 0}, {-1, 1}, { 1, 1} },             // 6
    };
    const int idx = (pips >= 1 && pips <= 6) ? (pips - 1) : 0;
    const float det = pf->ux * pf->vy - pf->uy * pf->vx;
    if (fabs_(det) < 1e-3f) return 0.0f;
    const float inv_d = 1.0f / det;
    const float dx = px - pf->cx, dy = py - pf->cy;
    const float lu = (dx * pf->vy - dy * pf->vx) * inv_d;
    const float lv = (pf->ux * dy - pf->uy * dx) * inv_d;
    float best_d2 = 100.0f;
    for (int k = 0; k < pips; k++) {
        float du = lu - (float)LAYOUT[idx][k][0] * 0.50f;
        float dv = lv - (float)LAYOUT[idx][k][1] * 0.50f;
        float d2 = du * du + dv * dv;
        if (d2 < best_d2) best_d2 = d2;
    }
    // Smooth AA ramp around r=0.20 (r^2 in [0.028, 0.054]) with zero sqrt_()!
    return clamp_((0.054f - best_d2) * (1.0f / 0.026f), 0.0f, 1.0f);
}

static void FACE_NOINLINE draw_dice_3d(uint32_t *row, int y, int from, int to)
{
    if (!dice_frame.active || y < dice_frame.y0 || y > dice_frame.y1) return;
    const float py = (float)y + 0.5f;
    const float sc = (float)FACE_SCALE;

    for (int di = 0; di < 2; di++) {
        const die_frame_t *df = &dice_frame.die[di];
        if (!df->active || y < df->y0 || y > df->y1) continue;
        const float alpha = df->alpha;
        if (alpha <= 0.01f) continue;

        // Soft cast shadow ellipse underneath the airborne die.
        float sdy = (py - df->shadow_y) / max_(df->shadow_ry, 1.0f);
        if (fabs_(sdy) < 1.0f) {
            float rem = 1.0f - sdy * sdy;
            float hx = df->shadow_rx * sqrt_(rem);
            int xl = max_(from, (int)(df->shadow_x - hx));
            int xr = min_(to, (int)(df->shadow_x + hx) + 1);
            float sh_fade = clamp_(1.0f - df->z * 0.004f, 0.35f, 1.0f) * alpha;
            for (int x = xl; x < xr; x++) {
                float sdx = ((float)x + 0.5f - df->shadow_x) / max_(df->shadow_rx, 1.0f);
                float q = 1.0f - (sdx * sdx + sdy * sdy);
                if (q > 0.0f) blend_px(&row[x], 0x05080F, (int)(115.0f * q * sh_fade));
            }
        }

        // Nat 20 golden rotating starburst glow behind settled critical die (zero per-pixel sqrt_!).
        if (dice_frame.crit_high && S.dice.t >= S.dice.roll_dur && di == 0) {
            float dy_g = py - df->y;
            float r_max = df->scale * 1.72f;
            if (fabs_(dy_g) < r_max) {
                float r_max2 = r_max * r_max;
                float inv_rmax2 = 1.0f / max_(r_max2, 1.0f);
                float hx = sqrt_(r_max2 - dy_g * dy_g);
                int xl = max_(from, (int)(df->x - hx));
                int xr = min_(to, (int)(df->x + hx) + 1);
                float ph = S.t * 0.14f;
                for (int x = xl; x < xr; x++) {
                    float dx_g = (float)x + 0.5f - df->x;
                    float r2 = dx_g * dx_g + dy_g * dy_g;
                    if (r2 >= r_max2) continue;
                    float u = 1.0f - r2 * inv_rmax2;
                    float ray = sin_((rim_turn(dx_g, dy_g) + ph) * 12.0f * 2.0f * PI);
                    float glow = u * (0.45f + 0.55f * max_(0.0f, ray));
                    blend_px(&row[x], 0xFFE066, (int)(165.0f * glow * alpha));
                }
            }
        }

        // Analytical 3D beveled metallic medallion coin (d2 / coin flip).
        if (df->is_coin) {
            float rx = df->scale * 0.86f;
            float flip = clamp_(fabs_(df->m[8]), 0.10f, 1.0f);
            float ry = rx * flip;
            float thick = 8.5f * sc * (1.0f - flip * 0.65f);
            float cy_c = df->y;
            float y_min = cy_c - ry - thick - 2.0f;
            float y_max = cy_c + ry + thick + 2.0f;
            if (py < y_min || py > y_max) continue;
            int xl = max_(from, (int)(df->x - rx - 3.0f));
            int xr = min_(to, (int)(df->x + rx + 3.0f));
            const uint32_t gold_rim = roomy(0xC98A00);
            const uint32_t gold_face = roomy(0xFFE066);
            const uint32_t gold_hi = roomy(0xFFF6C2);
            const char cch = (df->value == 1) ? 'H' : 'T';
            for (int x = xl; x < xr; x++) {
                float px = (float)x + 0.5f;
                float nx = (px - df->x) / max_(rx, 1.0f);
                float ny_front = (py - cy_c) / max_(ry, 1.0f);
                float ny_back = (py - (cy_c + thick)) / max_(ry, 1.0f);
                float df_f = sqrt_(nx * nx + ny_front * ny_front) - 1.0f;
                float df_b = sqrt_(nx * nx + ny_back * ny_back) - 1.0f;
                if (df_f > 0.03f && (df_b <= 0.0f || (fabs_(nx) < 1.0f && py >= cy_c && py <= cy_c + thick))) {
                    blend_px(&row[x], gold_rim, (int)(245.0f * alpha));
                } else if (df_f <= 0.03f) {
                    float cov = clamp_(-df_f * rx * 0.9f + 0.5f, 0.0f, 1.0f);
                    float sheen = clamp_(0.65f - fabs_(nx + ny_front * 0.6f + sin_(S.t * 3.0f) * 0.3f) * 0.7f, 0.0f, 1.0f);
                    uint32_t fc = (df_f > -0.14f) ? gold_rim : between(gold_face, gold_hi, (int)(sheen * 256.0f));
                    blend_px(&row[x], fc, (int)(250.0f * cov * alpha));
                    if (df_f < -0.18f && flip > 0.25f) {
                        float ux = (px - df->x) / (rx * 1.15f);
                        float uy = (py - cy_c) / max_(ry * 1.15f, 1.0f);
                        float cd = sdf_char_dist(cch, ux, uy);
                        float ca = clamp_((0.085f - cd) * 14.0f + 0.5f, 0.0f, 1.0f);
                        if (ca > 0.02f) blend_px(&row[x], roomy(0x7A4B00), (int)(240.0f * ca * alpha));
                    }
                }
            }
            continue;
        }

        // General convex polyhedron rasterizer (d4, d6, d8, d10, d100 pair, d12, d20).
        const int best_f = df->best_face;
        int xl = max_(from, (int)(df->x - df->scale * 1.35f));
        int xr = min_(to, (int)(df->x + df->scale * 1.35f));
        int llen = 0;
        while (dice_lbl_key[di][llen] && llen < 4) llen++;

        const int is_dark_die = (S.coat == 1) || (dice_frame.crit_low && S.dice.t >= S.dice.roll_dur);
        const int is_gold_crit = (dice_frame.crit_high && S.dice.t >= S.dice.roll_dur);
        const uint32_t pip_col = roomy(is_dark_die ? 0xFFF3B0 : 0x1E293B);
        const uint32_t num_col = roomy(is_gold_crit ? 0x3D1E00 : (is_dark_die ? 0xFFFFFF : 0x111827));
        const uint32_t num_shd = roomy(is_gold_crit ? 0xFFF6C2 : (is_dark_die ? 0x050814 : 0xFFFFFF));

        for (int fi = 0; fi < df->nfaces; fi++) {
            const proj_face_t *pf = &df->faces[fi];
            if (y < pf->y0 || y > pf->y1) continue;
            const int nv = pf->nverts;
            int fx0 = xl, fx1 = xr;
            float fmin = (float)fx0, fmax = (float)fx1;
            int empty = 0;
            for (int k = 0; k < nv; k++) {
                float bval = pf->e[k].ny * py + pf->e[k].c + 1.4f;
                float nx = pf->e[k].nx;
                if (fabs_(nx) < 1e-4f) {
                    if (bval < 0.0f) { empty = 1; break; }
                } else {
                    float bound = -bval / nx;
                    if (nx > 0.0f) { if (bound > fmin) fmin = bound; }
                    else { if (bound < fmax) fmax = bound; }
                }
            }
            if (empty || fmin > fmax) continue;
            fx0 = max_(xl, (int)fmin);
            fx1 = min_(xr, (int)fmax + 1);
            if (fx0 >= fx1) continue;

            int face_pips = 1;
            if (df->shape_kind == 2) {
                static const uint8_t OPP[6] = { 1, 6, 2, 5, 3, 4 };
                if (pf->face_id == 0) face_pips = clamp_(df->value, 1, 6);
                else if (pf->face_id == 1) face_pips = 7 - clamp_(df->value, 1, 6);
                else {
                    int a = clamp_(df->value, 1, 6);
                    int p = OPP[pf->face_id];
                    if (p == a || p == 7 - a) p = (a == 1 || a == 6) ? 2 : 1;
                    face_pips = p;
                }
            }
            const int show_num = (df->shape_kind != 2 && fi == best_f && llen > 0 && pf->nz > 0.30f);
            const float nh = df->scale * (llen >= 3 ? 0.42f : (llen == 2 ? 0.50f : 0.60f)) * max_(0.55f, pf->nz);
            const float ntot = nh * 0.66f * (float)llen;
            const float ntx0 = pf->cx - ntot * 0.5f;
            const float nty0 = pf->cy - nh * 0.55f;
            const float inv_ntot = show_num ? ((float)DICE_LBL_SZ / max_(ntot, 1.0f)) : 0.0f;
            const int l_row = show_num ? (int)((py - nty0) * ((float)DICE_LBL_SZ / max_(nh * 1.10f, 1.0f))) : -1;
            const uint8_t *l_a_row = (l_row >= 0 && l_row < DICE_LBL_SZ) ? &dice_lbl_a[di][l_row * DICE_LBL_SZ] : 0;
            const uint8_t *l_s_row = (l_row >= 0 && l_row < DICE_LBL_SZ) ? &dice_lbl_shd[di][l_row * DICE_LBL_SZ] : 0;

            for (int x = fx0; x < fx1; x++) {
                float px = (float)x + 0.5f;
                float md = 1e6f;
                for (int k = 0; k < nv; k++) {
                    float dd = pf->e[k].nx * px + pf->e[k].ny * py + pf->e[k].c;
                    if (dd < md) md = dd;
                }
                if (md < -1.1f) continue;
                float cov = clamp_(md * 0.68f + 0.5f, 0.0f, 1.0f);
                uint32_t col = pf->fill;
                if (md < 2.2f * sc) {
                    float em = clamp_(1.0f - md / (2.2f * sc), 0.0f, 1.0f);
                    col = between(col, pf->edge_col, (int)(em * 205.0f));
                }
                blend_px(&row[x], col, (int)(252.0f * cov * alpha));

                if (df->shape_kind == 2 && md > 2.0f * sc) {
                    float pa = d6_pip_alpha(pf, face_pips, px, py);
                    if (pa > 0.02f) blend_px(&row[x], pip_col, (int)(242.0f * pa * alpha));
                } else if (l_a_row && md > 1.8f * sc && px >= ntx0 && px < ntx0 + ntot) {
                    int lc = (int)((px - ntx0) * inv_ntot);
                    if (lc >= 0 && lc < DICE_LBL_SZ) {
                        uint8_t ca = l_a_row[lc];
                        if (ca > 5) {
                            blend_px(&row[x], num_col, (int)((float)ca * alpha));
                        } else {
                            uint8_t sh = l_s_row[lc];
                            if (sh > 5) blend_px(&row[x], num_shd, (int)((float)sh * alpha));
                        }
                    }
                }
            }
        }
    }
}

// Out-of-line flash/I-cache helper: keeps ~4-5 KB of analytical rim code out of precious internal IRAM.
static void FACE_NOINLINE draw_rim_overlays(uint32_t *row, int y, int from, int to)
{
    const float cx_mid = W * 0.5f, dy = y + 0.5f - H * 0.5f, dy2 = dy * dy;
    const coat_art_t *art = &coat_arts[(S.coat >= 0 && S.coat < FACE_COATS) ? S.coat : 0];
    if (S.expr == FACE_LISTENING) {
        const float r_in = (178.0f - (3.0f + S.hear_s * 10.0f + sin_(S.t * 3.0f) * 0.8f)) * FACE_SCALE;
        const float r_in2 = r_in * r_in;
        const float r_lo2 = (r_in - 0.7f) * (r_in - 0.7f);
        const float r_hi2 = (r_in + 0.7f) * (r_in + 0.7f);
        const uint32_t c = roomy(coats[S.coat].glow);
        const uint32_t rb = c & 0xFF00FF, cg = (c >> 8) & 255;
        int l_end = to, r_start = to;
        if (dy2 < r_in2) {
            const float hx = sqrt_(r_in2 - dy2) - 1.0f;
            l_end = min_(to, (int)(cx_mid - hx) + 2);
            r_start = max_(from, (int)(cx_mid + hx) - 1);
        }
        for (int seg = 0; seg < 2; seg++) {
            int x0 = seg == 0 ? from : r_start;
            int x1 = seg == 0 ? l_end : to;
            if (seg == 1 && r_start <= l_end) x0 = l_end;
            for (int x = x0; x < x1; x++) {
                float dx = x + 0.5f - cx_mid;
                float r2 = dx * dx + dy2;
                if (r2 <= r_lo2) continue;
                int a = 230;
                if (r2 < r_hi2) {
                    float t = clamp_((sqrt_(r2) - (r_in - 0.7f)) * (1.0f / 1.4f), 0.0f, 1.0f);
                    a = (int)(a * t);
                }
                if (a) {
                    uint32_t o = row[x], z = (uint32_t)a, n = 256 - z;
                    int og = (int)((o >> 8) & 255);
                    row[x] = ((((o & 0xFF00FF) * n + rb * z) >> 8) & 0xFF00FF) |
                             ((uint32_t)(og + (((int)cg - og) * (int)z >> 8)) << 8 & 0x00FF00);
                }
            }
            if (l_end >= to) break;
        }
    }
    if (S.timer_prog > 0.001f) {
        const float k = (S.timer_urgent ? (9.0f + sin_(S.t * 9.0f) * 2.5f) : 7.5f) * FACE_SCALE;
        const float r_in = 179.0f * FACE_SCALE - k;
        const float r_in2 = r_in * r_in;
        const float r_lo2 = (r_in - 0.7f) * (r_in - 0.7f);
        const float r_hi2 = (r_in + 0.7f) * (r_in + 0.7f);
        const float r_mid = 179.0f * FACE_SCALE - k * 0.5f;
        const uint32_t c_a = roomy(S.timer_urgent ? 0xFF6B4A : art->rim_a);
        const uint32_t c_b = roomy(S.timer_urgent ? 0xFFD166 : art->rim_b);
        const uint32_t c_off = roomy(coats[S.coat].chalk);
        const float prog = S.timer_prog;
        const float head_ang = prog * 2.0f * PI - PI * 0.5f;
        const float head_x = cx_mid + cos_(head_ang) * r_mid;
        const float head_y = H * 0.5f + sin_(head_ang) * r_mid;
        const float head_r2 = (9.5f * FACE_SCALE) * (9.5f * FACE_SCALE);
        int l_end = to, r_start = to;
        if (dy2 < r_in2) {
            const float hx = sqrt_(r_in2 - dy2) - 1.0f;
            l_end = min_(to, (int)(cx_mid - hx) + 2);
            r_start = max_(from, (int)(cx_mid + hx) - 1);
        }
        for (int seg = 0; seg < 2; seg++) {
            int x0 = seg == 0 ? from : r_start;
            int x1 = seg == 0 ? l_end : to;
            if (seg == 1 && r_start <= l_end) x0 = l_end;
            for (int x = x0; x < x1; x++) {
                float dx = x + 0.5f - cx_mid;
                float r2 = dx * dx + dy2;
                float hdx = (x + 0.5f) - head_x, hdy = (y + 0.5f) - head_y;
                float hd2 = hdx * hdx + hdy * hdy;
                if (r2 <= r_lo2 && hd2 >= head_r2) continue;
                const float turn = rim_turn(dx, dy);
                const int active = turn <= prog;
                int a = active ? 245 : 58;
                uint32_t col = c_off;
                if (active) {
                    if (S.coat == 5 && !S.timer_urgent) {
                        col = roomy(hsv_rgb(turn + S.t * 0.35f, 0.88f, 1.0f));
                    } else {
                        col = between(c_a, c_b, (int)(clamp_(turn / max_(prog, 0.01f), 0.0f, 1.0f) * 256.0f));
                    }
                } else {
                    float tick = turn * 12.0f;
                    tick -= (float)(int)tick;
                    if (tick < 0.08f || tick > 0.92f) a = 128;
                }
                if (r2 < r_hi2) {
                    float t = clamp_((sqrt_(r2) - (r_in - 0.7f)) * (1.0f / 1.4f), 0.0f, 1.0f);
                    a = (int)(a * t);
                }
                if (r2 > r_lo2 && a > 0) blend_px(&row[x], col, a);
                if (hd2 < head_r2) {
                    float hg = clamp_(1.0f - sqrt_(hd2) / (9.5f * FACE_SCALE), 0.0f, 1.0f);
                    blend_px(&row[x], 0xFFFFFF, (int)(250.0f * hg * hg));
                }
            }
            if (l_end >= to) break;
        }
    } else if (S.toast_t > 0.001f) {
        const float fade = min_(1.0f, (S.toast_dur - S.toast_t) * 8.0f) * min_(1.0f, S.toast_t * 2.5f);
        const float r_in = (179.0f - 8.5f) * FACE_SCALE;
        const float r_in2 = r_in * r_in;
        const float r_lo2 = (r_in - 0.7f) * (r_in - 0.7f);
        const float r_hi2 = (r_in + 0.7f) * (r_in + 0.7f);
        const uint32_t c_on = roomy(S.toast_rgb);
        const uint32_t c_off = roomy(0xFFFFFF);
        const uint32_t rb_on = c_on & 0xFF00FF, cg_on = (c_on >> 8) & 255;
        const uint32_t rb_off = c_off & 0xFF00FF, cg_off = (c_off >> 8) & 255;
        const int is_full = S.toast_prog >= 0.999f;
        const int is_rb = S.toast_rainbow != 0;
        const float prog = S.toast_prog;
        int l_end = to, r_start = to;
        if (dy2 < r_in2) {
            const float hx = sqrt_(r_in2 - dy2) - 1.0f;
            l_end = min_(to, (int)(cx_mid - hx) + 2);
            r_start = max_(from, (int)(cx_mid + hx) - 1);
        }
        for (int seg = 0; seg < 2; seg++) {
            int x0 = seg == 0 ? from : r_start;
            int x1 = seg == 0 ? l_end : to;
            if (seg == 1 && r_start <= l_end) x0 = l_end;
            for (int x = x0; x < x1; x++) {
                float dx = x + 0.5f - cx_mid;
                float r2 = dx * dx + dy2;
                if (r2 <= r_lo2) continue;
                int a = 0;
                uint32_t rb = rb_on, cg = cg_on;
                if (is_full) {
                    a = (int)(235.0f * fade);
                    if (is_rb) {
                        uint32_t hc = roomy(hsv_rgb(rim_turn(dx, dy) + S.t * 0.6f, 0.85f, 1.0f));
                        rb = hc & 0xFF00FF;
                        cg = (hc >> 8) & 255;
                    }
                } else {
                    const int active = rim_turn(dx, dy) <= prog;
                    a = (int)((active ? 245.0f : 55.0f) * fade);
                    if (!active) {
                        rb = rb_off;
                        cg = cg_off;
                    }
                }
                if (r2 < r_hi2) {
                    float t = clamp_((sqrt_(r2) - (r_in - 0.7f)) * (1.0f / 1.4f), 0.0f, 1.0f);
                    a = (int)(a * t);
                }
                if (a) {
                    uint32_t o = row[x], z = (uint32_t)a, n = 256 - z;
                    int og = (int)((o >> 8) & 255);
                    row[x] = ((((o & 0xFF00FF) * n + rb * z) >> 8) & 0xFF00FF) |
                             ((uint32_t)(og + (((int)cg - og) * (int)z >> 8)) << 8 & 0x00FF00);
                }
            }
            if (l_end >= to) break;
        }
    } else if (S.connecting && S.expr != FACE_LISTENING) {
        const float r_in = (179.0f - 5.5f) * FACE_SCALE;
        const float r_in2 = r_in * r_in;
        const float r_lo2 = (r_in - 0.7f) * (r_in - 0.7f);
        const float r_hi2 = (r_in + 0.7f) * (r_in + 0.7f);
        const uint32_t c = roomy(0x38D9FF);
        const uint32_t rb = c & 0xFF00FF, cg = (c >> 8) & 255;
        float head = S.t * 0.85f;
        head -= (float)(int)head;
        int l_end = to, r_start = to;
        if (dy2 < r_in2) {
            const float hx = sqrt_(r_in2 - dy2) - 1.0f;
            l_end = min_(to, (int)(cx_mid - hx) + 2);
            r_start = max_(from, (int)(cx_mid + hx) - 1);
        }
        for (int seg = 0; seg < 2; seg++) {
            int x0 = seg == 0 ? from : r_start;
            int x1 = seg == 0 ? l_end : to;
            if (seg == 1 && r_start <= l_end) x0 = l_end;
            for (int x = x0; x < x1; x++) {
                float dx = x + 0.5f - cx_mid;
                float r2 = dx * dx + dy2;
                if (r2 <= r_lo2) continue;
                float dist = head - rim_turn(dx, dy);
                if (dist < 0.0f) dist += 1.0f;
                if (dist > 0.22f) continue;
                int a = (int)(235.0f * (1.0f - dist * (1.0f / 0.22f)));
                if (r2 < r_hi2) {
                    float t = clamp_((sqrt_(r2) - (r_in - 0.7f)) * (1.0f / 1.4f), 0.0f, 1.0f);
                    a = (int)(a * t);
                }
                if (a) {
                    uint32_t o = row[x], z = (uint32_t)a, n = 256 - z;
                    int og = (int)((o >> 8) & 255);
                    row[x] = ((((o & 0xFF00FF) * n + rb * z) >> 8) & 0xFF00FF) |
                             ((uint32_t)(og + (((int)cg - og) * (int)z >> 8)) << 8 & 0x00FF00);
                }
            }
            if (l_end >= to) break;
        }
    } else if (S.ambient != 0 && S.expr != FACE_LISTENING) {
        const int is_breath = (S.ambient == 1);
        float w_px = 14.0f;
        float alpha_peak = 195.0f;
        uint32_t amb_col = 0xFFA94D;
        if (is_breath) {
            float cyc = S.t * (1.0f / 14.0f);
            float phase = (cyc - (float)(int)cyc) * 14.0f;
            float b = (phase < 4.0f) ? smooth_(phase * 0.25f)
                    : (phase < 8.0f) ? 1.0f
                    : (1.0f - smooth_((phase - 8.0f) * (1.0f / 6.0f)));
            w_px = 5.0f + 15.0f * b;
            alpha_peak = 160.0f + 85.0f * b;
            amb_col = between(0x4A90E2, 0x38F2D6, (int)(b * 256.0f));
        } else {
            alpha_peak = 185.0f * (0.85f + 0.15f * sin_(S.t * 1.4f));
        }
        const float r_out = 180.0f * FACE_SCALE;
        const float w_s = w_px * FACE_SCALE;
        const float r_in = r_out - w_s;
        const float r_in2 = r_in * r_in;
        const float inv_w = 1.0f / max_(w_s, 1.0f);
        const uint32_t c = roomy(amb_col);
        const uint32_t rb = c & 0xFF00FF, cg = (c >> 8) & 255;
        int l_end = to, r_start = to;
        if (dy2 < r_in2) {
            const float hx = sqrt_(r_in2 - dy2) - 1.0f;
            l_end = min_(to, (int)(cx_mid - hx) + 2);
            r_start = max_(from, (int)(cx_mid + hx) - 1);
        }
        for (int seg = 0; seg < 2; seg++) {
            int x0 = seg == 0 ? from : r_start;
            int x1 = seg == 0 ? l_end : to;
            if (seg == 1 && r_start <= l_end) x0 = l_end;
            for (int x = x0; x < x1; x++) {
                float dx = x + 0.5f - cx_mid;
                float r2 = dx * dx + dy2;
                if (r2 <= r_in2) continue;
                float u = clamp_((sqrt_(r2) - r_in) * inv_w, 0.0f, 1.0f);
                int a = (int)(alpha_peak * u * u);
                if (a) {
                    uint32_t o = row[x], z = (uint32_t)a, n = 256 - z;
                    int og = (int)((o >> 8) & 255);
                    row[x] = ((((o & 0xFF00FF) * n + rb * z) >> 8) & 0xFF00FF) |
                             ((uint32_t)(og + (((int)cg - og) * (int)z >> 8)) << 8 & 0x00FF00);
                }
            }
            if (l_end >= to) break;
        }
    }
    if (n_bezel_dots > 0 && y >= bezel_y0 && y <= bezel_y1) {
        const float py = (float)y + 0.5f;
        for (int i = 0; i < n_bezel_dots; i++) {
            const bezel_dot_t *bd = &bezel_dots[i];
            if (y < bd->y0 || y > bd->y1) continue;
            int xl = max_(from, (int)bd->x0);
            int xr = min_(to, (int)bd->x1);
            if (xl >= xr) continue;
            float dy_d = py - bd->cy;
            float dy_d2 = dy_d * dy_d;
            for (int x = xl; x < xr; x++) {
                float dx_d = (float)x + 0.5f - bd->cx;
                float q = 1.0f - (dx_d * dx_d + dy_d2) * bd->inv_r2;
                if (q > 0.0f) {
                    blend_px(&row[x], bd->col, (int)(q * (float)bd->alpha256));
                }
            }
        }
    }
    if (pill_cache.valid && pill_cache.fade_256 > 0) {
        draw_cat_timepiece(row, y, from, to);
    }
    if (dice_frame.active) {
        draw_dice_3d(row, y, from, to);
    }
}

// Shared uniform-alpha span helper (called from both FILL_MASK and normal FILL): keeps draw_strip compact in IRAM.
static void FACE_NOINLINE fill_span_alpha(uint32_t *row, int s0, int s1, uint32_t c, int al)
{
    uint32_t n = 256 - (uint32_t)al;
    uint32_t rb2 = (c & 0xFF00FF) * (uint32_t)al;
    uint32_t g2 = (c & 0x00FF00) * (uint32_t)al;
    int x = s0;
    for (; x + 1 <= s1; x += 2) {
        uint32_t o0 = row[x], o1 = row[x + 1];
        row[x]     = (((o0 & 0xFF00FF) * n + rb2) >> 8 & 0xFF00FF) | (((o0 & 0x00FF00) * n + g2) >> 8 & 0x00FF00);
        row[x + 1] = (((o1 & 0xFF00FF) * n + rb2) >> 8 & 0xFF00FF) | (((o1 & 0x00FF00) * n + g2) >> 8 & 0x00FF00);
    }
    if (x <= s1) {
        uint32_t o = row[x];
        row[x] = (((o & 0xFF00FF) * n + rb2) >> 8 & 0xFF00FF) | (((o & 0x00FF00) * n + g2) >> 8 & 0x00FF00);
    }
}

static void FACE_HOT FACE_NOINLINE draw_strip(int thread, int y0, int y1, uint16_t *out)
{
    static const uint32_t dither_row[4][4] = {
        { (0 >> 1) << 16 | (0 >> 2) << 8 | (0 >> 1), (8 >> 1) << 16 | (8 >> 2) << 8 | (8 >> 1),
          (2 >> 1) << 16 | (2 >> 2) << 8 | (2 >> 1), (10 >> 1) << 16 | (10 >> 2) << 8 | (10 >> 1) },
        { (12 >> 1) << 16 | (12 >> 2) << 8 | (12 >> 1), (4 >> 1) << 16 | (4 >> 2) << 8 | (4 >> 1),
          (14 >> 1) << 16 | (14 >> 2) << 8 | (14 >> 1), (6 >> 1) << 16 | (6 >> 2) << 8 | (6 >> 1) },
        { (3 >> 1) << 16 | (3 >> 2) << 8 | (3 >> 1), (11 >> 1) << 16 | (11 >> 2) << 8 | (11 >> 1),
          (1 >> 1) << 16 | (1 >> 2) << 8 | (1 >> 1), (9 >> 1) << 16 | (9 >> 2) << 8 | (9 >> 1) },
        { (15 >> 1) << 16 | (15 >> 2) << 8 | (15 >> 1), (7 >> 1) << 16 | (7 >> 2) << 8 | (7 >> 1),
          (13 >> 1) << 16 | (13 >> 2) << 8 | (13 >> 1), (5 >> 1) << 16 | (5 >> 2) << 8 | (5 >> 1) },
    };
    work_t *w = &works[thread];
    uint32_t *row = w->row;
    uint8_t *cov = w->cov;

    const int count = gather(w, y0, y1);

    for (int y = y0; y < y1; y++, out += W) {
        // Fur, lighter in the middle. Precomputed bounds eliminate per-pixel float & q >= 256 checks.
        const int from = row_from[y], to = row_to[y];
        const int32_t ky = row_ky[y];
        const int in0 = fur_in0[y], in1 = fur_in1[y];
        const uint32_t fur_edge = fur[256];
#define FILL_EDGE(start_x, end_x) do { \
    int _fx = (start_x), _fe = (end_x); \
    for (; _fx + 1 < _fe; _fx += 2) { row[_fx] = fur_edge; row[_fx + 1] = fur_edge; } \
    if (_fx < _fe) row[_fx] = fur_edge; \
} while (0)
        if (in0 >= in1) {
            FILL_EDGE(from, to);
        } else {
            if (in0 > from) FILL_EDGE(from, in0);
            if (in1 < to) FILL_EDGE(in1, to);
            const int half_w = W / 2;
            int sym0 = in0 > (W - in1) ? in0 : (W - in1);
            if (sym0 > half_w) sym0 = half_w;
            for (int x = in0; x < sym0; x++) row[x] = fur[(ky + across[x]) >> 8];
            for (int x = W - sym0; x < in1; x++) row[x] = fur[(ky + across[x]) >> 8];
            int xl = sym0;
            for (; xl + 1 < half_w; xl += 2) {
                uint32_t fc0 = fur[(ky + across[xl]) >> 8];
                uint32_t fc1 = fur[(ky + across[xl + 1]) >> 8];
                row[xl] = fc0;
                row[W - 1 - xl] = fc0;
                row[xl + 1] = fc1;
                row[W - 2 - xl] = fc1;
            }
            while (xl < half_w) {
                uint32_t fc = fur[(ky + across[xl]) >> 8];
                row[xl] = fc;
                row[W - 1 - xl] = fc;
                xl++;
            }
        }
#undef FILL_EDGE

        for (int i = 0; i < count; i++) {
            const shape_t *s = &shapes[w->near[i]];
            int in = s->y1 > y && s->y0 < y + 1, lo = W, hi = -1, s0 = 1, s1 = 0, m = s->mask;
            if (s->op == MASK_SET) {
                if (in) {
                    if (s->kind == ELLIPSE) ellipse_coverage(w, s, y, 1, w->mask, &lo, &hi, &s0, &s1);
                    else coverage(w, i, y, 1, w->mask, &lo, &hi, &s0, &s1);
                }
                w->m_lo = lo; w->m_hi = hi; w->m_in = s0; w->m_out = s1;
                continue;
            }
            if (s->op == MASK_MUL) {
                if (w->m_hi < 0) continue;
                if (in) {
                    if (s->kind == ELLIPSE) ellipse_coverage(w, s, y, 1, cov, &lo, &hi, &s0, &s1);
                    else coverage(w, i, y, 1, cov, &lo, &hi, &s0, &s1);
                }
                if (lo < w->m_lo) lo = w->m_lo;
                if (hi > w->m_hi) hi = w->m_hi;
                if (hi < lo) { w->m_lo = W; w->m_hi = -1; w->m_in = 1; w->m_out = 0; continue; }
                uint8_t *k = w->mask;
                if (s0 < w->m_in) s0 = w->m_in;
                if (s1 > w->m_out) s1 = w->m_out;
                if (s1 < s0) { s0 = hi + 1; s1 = hi; }
                for (int x = lo; x < s0; x++) k[x] = (uint8_t)(k[x] * cov[x] * 257 >> 16);
                for (int x = s1 + 1; x <= hi; x++) k[x] = (uint8_t)(k[x] * cov[x] * 257 >> 16);
                w->m_lo = lo; w->m_hi = hi; w->m_in = s0; w->m_out = s1;
                continue;
            }
            if (!in || (m && w->m_hi < 0)) continue;

            uint32_t c = s->c0;
            int al = s->al;
            if (s->paint == VERTICAL) c = between(c, s->c1, (int)(clamp_((y + 0.5f - s->gy) * s->inv, 0, 1) * 256));
            const uint32_t rb = c & 0xFF00FF, cg = c >> 8 & 255;
            // 3-multiply alpha blend: packed RB (2 muls) + scalar G (1 mul)
#define BLEND(x, a) do { uint32_t _o = row[x], _z = (uint32_t)(a), _n = 256 - _z; \
    int _og = (int)((_o >> 8) & 255); \
    uint32_t _rb = (((_o & 0xFF00FF) * _n + rb * _z) >> 8) & 0xFF00FF; \
    uint32_t _ng = (uint32_t)(_og + (((int)cg - _og) * (int)_z >> 8)) << 8; \
    row[x] = _rb | (_ng & 0x00FF00); } while (0)

            if (s->kind == RADIAL_OVAL) {
                float dy = (y + 0.5f - s->gy) * s->gq;
                float rem = s->gr * s->gr - dy * dy;
                if (rem <= 0) continue;
                float hx = sqrt_(rem);
                lo = (int)(s->gx - hx);
                hi = (int)(s->gx + hx);
                const uint8_t *k = 0;
                if (m) {
                    k = w->mask;
                    if (lo < w->m_lo) lo = w->m_lo;
                    if (hi > w->m_hi) hi = w->m_hi;
                }
                if (lo < from) lo = from;
                if (hi >= to) hi = to - 1;
                if (hi < lo) continue;
                float dx = lo + 0.5f - s->gx, inv = s->inv * 65536 * 256;
                int q = (int)max_(256 * 65536.0f - (dx * dx + dy * dy) * inv, -2.0e9f);
                int step = (int)(-(2 * dx + 1) * inv), more = (int)(-2 * inv);
                if (!k) {
                    const uint32_t g_col = c & 0x00FF00;
                    int x = lo;
                    if (s->gr >= 36.0f) {
                        // Wide soft radial fade (muzzle, blush): share alpha across 4-pixel blocks.
                        int q4 = q + ((3 * step) >> 1) + ((3 * more) >> 3);
                        int step4 = 4 * step + 12 * more, more16 = 16 * more;
                        for (; x + 3 <= hi; x += 4, q4 += step4, step4 += more16) {
                            int t = q4 >> 16;
                            if (t <= 0) continue;
                            if (t > 256) t = 256;
                            uint32_t z = (uint32_t)(al * rad_curve[t] >> 8);
                            if (!z) continue;
                            uint32_t n = 256 - z, rb_z = rb * z, g_z = g_col * z;
                            uint32_t o0 = row[x], o1 = row[x + 1], o2 = row[x + 2], o3 = row[x + 3];
                            row[x]     = (((o0 & 0xFF00FF) * n + rb_z) >> 8 & 0xFF00FF) | (((o0 & 0x00FF00) * n + g_z) >> 8 & 0x00FF00);
                            row[x + 1] = (((o1 & 0xFF00FF) * n + rb_z) >> 8 & 0xFF00FF) | (((o1 & 0x00FF00) * n + g_z) >> 8 & 0x00FF00);
                            row[x + 2] = (((o2 & 0xFF00FF) * n + rb_z) >> 8 & 0xFF00FF) | (((o2 & 0x00FF00) * n + g_z) >> 8 & 0x00FF00);
                            row[x + 3] = (((o3 & 0xFF00FF) * n + rb_z) >> 8 & 0xFF00FF) | (((o3 & 0x00FF00) * n + g_z) >> 8 & 0x00FF00);
                        }
                    } else {
                        int q2 = q + (step >> 1);
                        int step2 = 2 * step + 2 * more, more4 = 4 * more;
                        for (; x + 1 <= hi; x += 2, q2 += step2, step2 += more4) {
                            int t = q2 >> 16;
                            if (t <= 0) continue;
                            if (t > 256) t = 256;
                            uint32_t z = (uint32_t)(al * rad_curve[t] >> 8);
                            if (!z) continue;
                            uint32_t n = 256 - z, rb_z = rb * z, g_z = g_col * z;
                            uint32_t o0 = row[x], o1 = row[x + 1];
                            row[x]     = (((o0 & 0xFF00FF) * n + rb_z) >> 8 & 0xFF00FF) | (((o0 & 0x00FF00) * n + g_z) >> 8 & 0x00FF00);
                            row[x + 1] = (((o1 & 0xFF00FF) * n + rb_z) >> 8 & 0xFF00FF) | (((o1 & 0x00FF00) * n + g_z) >> 8 & 0x00FF00);
                        }
                    }
                    for (; x <= hi; x++) {
                        float dx_last = x + 0.5f - s->gx;
                        int ql = (int)max_(256 * 65536.0f - (dx_last * dx_last + dy * dy) * inv, -2.0e9f);
                        int t = ql >> 16;
                        if (t > 0) {
                            if (t > 256) t = 256;
                            int a = al * rad_curve[t] >> 8;
                            if (a) BLEND(x, a);
                        }
                    }
                } else {
                    const uint32_t g_col = c & 0x00FF00;
                    int ms0 = w->m_in, ms1 = w->m_out;
                    if (ms0 < lo) ms0 = lo;
                    if (ms1 > hi) ms1 = hi;
                    if (ms1 < ms0) { ms0 = hi + 1; ms1 = hi; }
                    int x = lo;
                    for (; x < ms0; x++, q += step, step += more) {
                        int t = q >> 16;
                        if (t <= 0) continue;
                        if (t > 256) t = 256;
                        int a = (al * rad_curve[t] >> 8) * (k[x] + 1) >> 8;
                        if (a) BLEND(x, a);
                    }
                    // Fast 2-pixel unrolled interior (fully inside mask, zero k[x] lookups).
                    int q2 = q + (step >> 1);
                    int step2 = 2 * step + 2 * more, more4 = 4 * more;
                    for (; x + 1 <= ms1; x += 2, q2 += step2, step2 += more4) {
                        int t = q2 >> 16;
                        if (t <= 0) continue;
                        if (t > 256) t = 256;
                        uint32_t z = (uint32_t)(al * rad_curve[t] >> 8);
                        if (!z) continue;
                        uint32_t n = 256 - z, rb_z = rb * z, g_z = g_col * z;
                        uint32_t o0 = row[x], o1 = row[x + 1];
                        row[x]     = (((o0 & 0xFF00FF) * n + rb_z) >> 8 & 0xFF00FF) | (((o0 & 0x00FF00) * n + g_z) >> 8 & 0x00FF00);
                        row[x + 1] = (((o1 & 0xFF00FF) * n + rb_z) >> 8 & 0xFF00FF) | (((o1 & 0x00FF00) * n + g_z) >> 8 & 0x00FF00);
                    }
                    if (x <= hi) {
                        float dx_r = x + 0.5f - s->gx;
                        int qr = (int)max_(256 * 65536.0f - (dx_r * dx_r + dy * dy) * inv, -2.0e9f);
                        int sr = (int)(-(2 * dx_r + 1) * inv);
                        for (; x <= hi; x++, qr += sr, sr += more) {
                            int t = qr >> 16;
                            if (t <= 0) continue;
                            if (t > 256) t = 256;
                            int a = al * rad_curve[t] >> 8;
                            if (x > ms1) a = a * (k[x] + 1) >> 8;
                            if (a) BLEND(x, a);
                        }
                    }
                }
                continue;
            }

            if (s->op == FILL_MASK) {
                const uint8_t *k = w->mask;
                lo = w->m_lo; hi = w->m_hi; s0 = w->m_in; s1 = w->m_out;
                if (lo < from) lo = from;
                if (hi >= to) hi = to - 1;
                if (hi < lo) continue;
                if (s0 < lo) s0 = lo;
                if (s1 > hi) s1 = hi;
                if (s1 < s0) { s0 = hi + 1; s1 = hi; }
                for (int x = lo; x < s0; x++) { int a = (k[x] + 1) * al >> 8; if (a) BLEND(x, a); }
                if (al >= 256) {
                    int x = s0;
                    for (; x + 3 <= s1; x += 4) { row[x] = c; row[x + 1] = c; row[x + 2] = c; row[x + 3] = c; }
                    for (; x <= s1; x++) row[x] = c;
                } else {
                    fill_span_alpha(row, s0, s1, c, al);
                }
                for (int x = s1 + 1; x <= hi; x++) { int a = (k[x] + 1) * al >> 8; if (a) BLEND(x, a); }
                continue;
            }

            if (s->kind == ELLIPSE) ellipse_coverage(w, s, y, m, cov, &lo, &hi, &s0, &s1);
            else coverage(w, i, y, m, cov, &lo, &hi, &s0, &s1);
            const uint8_t *k = 0;
            if (m) {
                k = w->mask;
                if (lo < w->m_lo) lo = w->m_lo;
                if (hi > w->m_hi) hi = w->m_hi;
                if (s0 < w->m_in) s0 = w->m_in;
                if (s1 > w->m_out) s1 = w->m_out;
            }
            if (lo < from) lo = from;
            if (hi >= to) hi = to - 1;
            if (hi < lo) continue;
            if (s0 < lo) s0 = lo;
            if (s1 > hi) s1 = hi;
            if (s1 < s0) { s0 = hi + 1; s1 = hi; }

#define COVERED(x) ((k ? cov[x] * k[x] * 257 >> 16 : cov[x]) + 1)
            for (int x = lo; x < s0; x++) { int a = COVERED(x) * al >> 8; if (a) BLEND(x, a); }
            if (al >= 256) {
                int x = s0;
                for (; x + 3 <= s1; x += 4) { row[x] = c; row[x + 1] = c; row[x + 2] = c; row[x + 3] = c; }
                for (; x <= s1; x++) row[x] = c;
            } else {
                fill_span_alpha(row, s0, s1, c, al);
            }
            for (int x = s1 + 1; x <= hi; x++) { int a = COVERED(x) * al >> 8; if (a) BLEND(x, a); }
        }

        // Analytical rim overlays (zero polygon edges): out-of-line in I-cache to preserve internal IRAM.
        if (rim_active) {
            draw_rim_overlays(row, y, from, to);
        }

        // To the screen's 16-bit colour, dithered to hide the steps.
        row_to_565(row, dither_row[y & 3], out, from, to);
    }
}
void FACE_NOINLINE face_rows_on(int thread, int y0, int y1, uint16_t *out)
{
    for (int by = y0; by < y1; by += MAX_BAND) {
        int end_y = by + MAX_BAND < y1 ? by + MAX_BAND : y1;
        draw_strip(thread, by, end_y, out + (size_t)(by - y0) * W);
    }
}
void face_rows(int y0, int y1, uint16_t *out) { face_rows_on(0, y0, y1, out); }

static uint32_t fur_color_for(int cidx, int q, float phase)
{
    if (cidx == 5) {
        float u = (float)q * (1.0f / 256.0f);
        return hsv_rgb(phase + u * 0.85f, 0.28f + 0.56f * u, 1.00f - 0.08f * u);
    }
    const coat_t *c = &coats[(cidx >= 0 && cidx < FACE_COATS) ? cidx : 0];
    return between(c->mid, c->edge, q * q >> 8);
}

void face_prepare(void)
{
    if (caches_dirty) {
        caches_dirty = 0;
        pill_cache.valid = 0;
        n_bezel_dots = 0;
        dice_lbl_key[0][0] = '\0';
        dice_lbl_key[1][0] = '\0';
    }
    static int ready, coat = -1;
    if (!ready) {
        for (int x = 0; x < W; x++) {
            float cx = (x + 0.5f) / FACE_SCALE - 180;
            across[x] = (uint16_t)(cx * cx * (65536 / (195 * 195.0f)));
        }
        for (int y = 0; y < H; y++) {
            float cy = (y + 0.5f) / FACE_SCALE - 180;
            float half = sqrt_(181 * 181 - cy * cy) * FACE_SCALE;
            int rf = (int)max_(0, W / 2 - half);
            int rt = (int)min_(W, W / 2 + half + 1);
            row_from[y] = (int16_t)rf;
            row_to[y] = (int16_t)rt;
            int32_t ky = (int32_t)((cy + 25) * (cy + 25) * (65536 * 256.0f / (195 * 195.0f)) / 256);
            row_ky[y] = ky;
            int i0 = rt, i1 = rf;
            for (int x = rf; x < rt; x++) {
                if (((ky + across[x]) >> 8) < 256) {
                    if (i0 == rt) i0 = x;
                    i1 = x + 1;
                }
            }
            fur_in0[y] = (int16_t)i0;
            fur_in1[y] = (int16_t)i1;
        }
        for (int t = 0; t <= 256; t++) rad_curve[t] = (uint16_t)(t * (512 - t) >> 8);
        ready = 1;
    }
    const float phase = S.t * 0.14f;
    if (S.coat_blend < 0.999f) {
        const int bq = (int)(smooth_(S.coat_blend) * 256.0f);
        for (int q = 0; q <= 256; q++) {
            uint32_t c_prev = fur_color_for(S.prev_coat, q, phase);
            uint32_t c_curr = fur_color_for(S.coat, q, phase);
            fur[q] = roomy(between(c_prev, c_curr, bq));
        }
        coat = -1;
    } else if (S.coat == 5 || coat != S.coat) {
        for (int q = 0; q <= 256; q++) {
            fur[q] = roomy(fur_color_for(S.coat, q, phase));
        }
        coat = S.coat;
    }
    build();
    prepare_dice_3d();
    prepare_cat_timepiece();
    rim_active = (uint8_t)(S.expr == FACE_LISTENING || S.timer_prog > 0.001f ||
                           S.connecting || S.toast_t > 0.001f || S.ambient != 0 ||
                           n_bezel_dots > 0 || (pill_cache.valid && pill_cache.fade_256 > 0) ||
                           dice_frame.active);
    for (int i = 0; i < nshapes; i++) {
        shape_t *s = &shapes[i];
        s->c0 = roomy(s->c0); s->c1 = roomy(s->c1);
        s->inv = s->paint == RADIAL ? 1 / (s->gr * s->gr) : s->paint == VERTICAL ? 1 / s->gr : 0;
        const float cy0 = clamp_(s->y0, -1000.0f, 1000.0f);
        const float cy1 = clamp_(s->y1, -1000.0f, 1000.0f);
        int iy0 = (int)cy0; if (cy0 < (float)iy0) iy0--;
        int iy1 = (int)cy1; if (cy1 > (float)iy1) iy1++;
        shape_y0[i] = (int16_t)iy0;
        shape_y1[i] = (int16_t)iy1;
        shape_is_mask[i] = (uint8_t)(s->op != FILL);
        if (s->kind == POLY && s->op != FILL_MASK && s->count >= 3) {
            const int first = s->first, cnt = s->count;
            pt a = pts[first + cnt - 1];
            for (int k = 0; k < cnt; k++) {
                pt b = pts[first + k];
                edge_slope[first + k] = (a.y != b.y) ? (b.x - a.x) / (b.y - a.y) : 0.0f;
                a = b;
            }
        }
    }
}
float face_mouth(void) { return max_(S.now.mo, 0); }
int face_shapes(void) { return nshapes; }
int face_points(void) { return npts; }
int face_edges(void) { return most_edges; }
