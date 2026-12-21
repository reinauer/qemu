/*
 * QEMU ATI SVGA emulation
 * 3D engine: the part that 2D drivers use for compositing
 *
 * Draws the triangles of a 3D_DRAW_IMMD packet with up to three texture
 * stages, each combining its arguments as A * B + C, into a 32 bpp
 * colour buffer, with alpha blending and a plane mask.  There is no
 * depth or stencil buffer, no fog, no lighting and no filtering, and
 * texture coordinates are interpolated without perspective correction.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/bswap.h"
#include "ati_int.h"
#include "ati_regs.h"
#include "qemu/log.h"
#include "trace.h"

#define R3D(s, reg) ((s)->regs.r3d[((reg) - R3D_REGS_START) >> 2])

#define ATI_3D_TEX_UNITS 3

/* SE_VTX_FMT, in the order the components follow X and Y */
#define VTX_W0          BIT(0)
#define VTX_FPCOLOR     BIT(1)
#define VTX_FPALPHA     BIT(2)
#define VTX_PKCOLOR     BIT(3)
#define VTX_FPSPEC      BIT(4)
#define VTX_FPFOG       BIT(5)
#define VTX_PKSPEC      BIT(6)
#define VTX_ST0         BIT(7)
#define VTX_ST1         BIT(8)
#define VTX_Q1          BIT(9)
#define VTX_ST2         BIT(10)
#define VTX_Q2          BIT(11)
#define VTX_ST3         BIT(12)
#define VTX_Q3          BIT(13)
#define VTX_Q0          BIT(14)
#define VTX_Z           BIT(31)

/* SE_VF_CNTL */
#define VF_PRIM_TYPE(x)         ((x) & 0xf)
#define VF_PRIM_WALK(x)         (((x) >> 4) & 3)
#define VF_PRIM_WALK_RING       3
#define VF_NUM_VERTICES(x)      ((x) >> 16)
#define VF_PRIM_TRI_LIST        4
#define VF_PRIM_TRI_FAN         5
#define VF_PRIM_TRI_STRIP       6
#define VF_PRIM_RECT_LIST       8

/* PP_TXCBLEND and PP_TXABLEND */
#define BLEND_COMP_ARG(n)       BIT(15 + (n))
#define BLEND_CTL(x)            (((x) >> 18) & 7)
#define BLEND_CTL_ADD           0
#define BLEND_CTL_SUBTRACT      1
#define BLEND_CTL_ADDSIGNED     2

/* RB3D_BLENDCNTL */
#define COMB_FCN(x)             (((x) >> 12) & 7)
#define SRC_BLEND(x)            (((x) >> 16) & 0x3f)
#define DST_BLEND(x)            (((x) >> 24) & 0x3f)
enum {
    BLEND_ZERO = 32, BLEND_ONE, BLEND_SRC_COLOR, BLEND_ONE_MINUS_SRC_COLOR,
    BLEND_DST_COLOR, BLEND_ONE_MINUS_DST_COLOR, BLEND_SRC_ALPHA,
    BLEND_ONE_MINUS_SRC_ALPHA, BLEND_DST_ALPHA, BLEND_ONE_MINUS_DST_ALPHA,
    BLEND_SRC_ALPHA_SATURATE,
};

/* Vertex attributes, interpolated across a triangle */
enum {
    ATTR_R, ATTR_G, ATTR_B, ATTR_A,
    ATTR_S0, ATTR_T0, ATTR_S1, ATTR_T1, ATTR_S2, ATTR_T2,
    ATTR_NUM
};

typedef struct ATI3DVertex {
    float x, y;
    float attr[ATTR_NUM];
} ATI3DVertex;

typedef struct ATI3DTexture {
    bool enabled;
    const uint8_t *bits;
    uint32_t format;
    int width, height, pitch, bypp;
    bool unnormalized;
} ATI3DTexture;

typedef struct ATI3DCtx {
    ATIVGAState *s;
    bool big_endian;
    bool vertex_color;
    uint32_t solid;
    uint32_t pp_cntl;
    uint32_t rb3d_cntl;
    uint32_t blendcntl;
    uint32_t planemask;
    ATI3DTexture tex[ATI_3D_TEX_UNITS];
    uint8_t *dst;
    int dst_pitch;
    int clip_x0, clip_y0, clip_x1, clip_y1;
    hwaddr dirty_start, dirty_end;
} ATI3DCtx;

typedef struct ATIColor {
    int r, g, b, a;
} ATIColor;

static uint32_t ati_3d_ld32(const ATI3DCtx *c, const uint8_t *p)
{
    return c->big_endian ? ldl_be_p(p) : ldl_le_p(p);
}

static void ati_3d_st32(const ATI3DCtx *c, uint8_t *p, uint32_t v)
{
    if (c->big_endian) {
        stl_be_p(p, v);
    } else {
        stl_le_p(p, v);
    }
}

static ATIColor ati_color(uint32_t argb)
{
    return (ATIColor) {
        (argb >> 16) & 0xff, (argb >> 8) & 0xff, argb & 0xff, argb >> 24
    };
}

static ATIColor ati_3d_fetch(const ATI3DCtx *c, const ATI3DTexture *t,
                             float s, float tc)
{
    const uint8_t *p;
    uint32_t v;
    ATIColor col;
    int x, y;

    if (!t->unnormalized) {
        s *= t->width;
        tc *= t->height;
    }
    x = (int)floorf(s);
    y = (int)floorf(tc);
    x = MIN(MAX(x, 0), t->width - 1);
    y = MIN(MAX(y, 0), t->height - 1);
    p = t->bits + y * t->pitch + x * t->bypp;

    switch (TXFORMAT_FORMAT(t->format)) {
    case TXFORMAT_I8:
        col = (ATIColor) { *p, *p, *p, *p };
        break;
    case TXFORMAT_AI88:
        v = c->big_endian ? lduw_be_p(p) : lduw_le_p(p);
        col = (ATIColor) { v & 0xff, v & 0xff, v & 0xff, v >> 8 };
        break;
    case TXFORMAT_RGB332:
        col = (ATIColor) { (*p >> 5) * 255 / 7, ((*p >> 2) & 7) * 255 / 7,
                           (*p & 3) * 85, 255 };
        break;
    case TXFORMAT_ARGB8888:
        col = ati_color(ati_3d_ld32(c, p));
        break;
    case TXFORMAT_RGB565:
        v = c->big_endian ? lduw_be_p(p) : lduw_le_p(p);
        col = (ATIColor) { ((v >> 11) & 0x1f) * 255 / 31,
                           ((v >> 5) & 0x3f) * 255 / 63,
                           (v & 0x1f) * 255 / 31, 255 };
        break;
    case TXFORMAT_ARGB1555:
        v = c->big_endian ? lduw_be_p(p) : lduw_le_p(p);
        col = (ATIColor) { ((v >> 10) & 0x1f) * 255 / 31,
                           ((v >> 5) & 0x1f) * 255 / 31,
                           (v & 0x1f) * 255 / 31, v & 0x8000 ? 255 : 0 };
        break;
    case TXFORMAT_ARGB4444:
        v = c->big_endian ? lduw_be_p(p) : lduw_le_p(p);
        col = (ATIColor) { ((v >> 8) & 0xf) * 17, ((v >> 4) & 0xf) * 17,
                           (v & 0xf) * 17, (v >> 12) * 17 };
        break;
    default:
        col = (ATIColor) { 0, 0, 0, 255 };
        break;
    }
    if (!(t->format & TXFORMAT_ALPHA_IN_MAP)) {
        col.a = 255;
    }
    return col;
}

static int ati_3d_mul(int a, int b)
{
    return (a * b + 127) / 255;
}

static int ati_3d_clamp(int v)
{
    return MIN(MAX(v, 0), 255);
}

/* Combine A * B + C, for one channel, as a texture stage's control says */
static int ati_3d_combine(uint32_t ctl, int a, int b, int cc)
{
    a = ctl & BLEND_COMP_ARG(0) ? 255 - a : a;
    b = ctl & BLEND_COMP_ARG(1) ? 255 - b : b;
    cc = ctl & BLEND_COMP_ARG(2) ? 255 - cc : cc;

    switch (BLEND_CTL(ctl)) {
    case BLEND_CTL_SUBTRACT:
        return ati_3d_clamp(ati_3d_mul(a, b) - cc);
    case BLEND_CTL_ADDSIGNED:
        return ati_3d_clamp(ati_3d_mul(a, b) + cc - 128);
    default:
        return ati_3d_clamp(ati_3d_mul(a, b) + cc);
    }
}

/* A colour argument of PP_TXCBLEND: one channel of a source */
static int ati_3d_color_arg(int sel, int ch, const ATIColor *cur,
                            const ATIColor *diffuse, const ATIColor *tfactor,
                            const ATIColor *tex)
{
    const ATIColor *src;
    bool alpha = sel & 1;

    switch (sel) {
    case 2 ... 3:
        src = cur;
        break;
    case 4 ... 5:
        src = diffuse;
        break;
    case 8 ... 9:
        src = tfactor;
        break;
    case 10 ... 15:
        src = &tex[(sel - 10) / 2];
        break;
    default:
        return 0;
    }
    if (alpha) {
        return src->a;
    }
    return ch == 0 ? src->r : ch == 1 ? src->g : src->b;
}

/* An alpha argument of PP_TXABLEND */
static int ati_3d_alpha_arg(int sel, const ATIColor *cur,
                            const ATIColor *diffuse, const ATIColor *tfactor,
                            const ATIColor *tex)
{
    switch (sel) {
    case 1:
        return cur->a;
    case 2:
        return diffuse->a;
    case 4:
        return tfactor->a;
    case 5 ... 7:
        return tex[sel - 5].a;
    default:
        return 0;
    }
}

static int ati_3d_factor(int f, int ch, const ATIColor *src,
                         const ATIColor *dst)
{
    int sc = ch == 0 ? src->r : ch == 1 ? src->g : ch == 2 ? src->b : src->a;
    int dc = ch == 0 ? dst->r : ch == 1 ? dst->g : ch == 2 ? dst->b : dst->a;

    switch (f) {
    case BLEND_ONE:
        return 255;
    case BLEND_SRC_COLOR:
        return sc;
    case BLEND_ONE_MINUS_SRC_COLOR:
        return 255 - sc;
    case BLEND_DST_COLOR:
        return dc;
    case BLEND_ONE_MINUS_DST_COLOR:
        return 255 - dc;
    case BLEND_SRC_ALPHA:
        return src->a;
    case BLEND_ONE_MINUS_SRC_ALPHA:
        return 255 - src->a;
    case BLEND_DST_ALPHA:
        return dst->a;
    case BLEND_ONE_MINUS_DST_ALPHA:
        return 255 - dst->a;
    case BLEND_SRC_ALPHA_SATURATE:
        return ch == 3 ? 255 : MIN(src->a, 255 - dst->a);
    default:
        return 0;
    }
}

static void ati_3d_pixel(ATI3DCtx *c, int x, int y, const float *attr)
{
    ATIColor tex[ATI_3D_TEX_UNITS] = { };
    ATIColor diffuse, cur, out;
    uint8_t *p = c->dst + y * c->dst_pitch + x * 4;
    uint32_t pix;
    int i, ch;

    if (c->vertex_color) {
        diffuse = (ATIColor) {
            ati_3d_clamp(attr[ATTR_R] * 255.0f + 0.5f),
            ati_3d_clamp(attr[ATTR_G] * 255.0f + 0.5f),
            ati_3d_clamp(attr[ATTR_B] * 255.0f + 0.5f),
            ati_3d_clamp(attr[ATTR_A] * 255.0f + 0.5f),
        };
    } else {
        diffuse = ati_color(c->solid);
    }
    for (i = 0; i < ATI_3D_TEX_UNITS; i++) {
        if (c->tex[i].enabled) {
            tex[i] = ati_3d_fetch(c, &c->tex[i], attr[ATTR_S0 + 2 * i],
                                  attr[ATTR_T0 + 2 * i]);
        }
    }

    cur = diffuse;
    for (i = 0; i < ATI_3D_TEX_UNITS; i++) {
        uint32_t cb, ab;
        ATIColor tf, next;

        if (!(c->pp_cntl & (PP_TEX_BLEND_0_ENABLE << i))) {
            continue;
        }
        cb = R3D(c->s, PP_TXCBLEND_0 + i * PP_TEX_UNIT_STRIDE);
        ab = R3D(c->s, PP_TXABLEND_0 + i * PP_TEX_UNIT_STRIDE);
        tf = ati_color(R3D(c->s, PP_TFACTOR_0 + i * PP_TEX_UNIT_STRIDE));
        for (ch = 0; ch < 3; ch++) {
            int v = ati_3d_combine(cb,
                ati_3d_color_arg(cb & 0x1f, ch, &cur, &diffuse, &tf, tex),
                ati_3d_color_arg((cb >> 5) & 0x1f, ch, &cur, &diffuse, &tf,
                                 tex),
                ati_3d_color_arg((cb >> 10) & 0x1f, ch, &cur, &diffuse, &tf,
                                 tex));
            if (ch == 0) {
                next.r = v;
            } else if (ch == 1) {
                next.g = v;
            } else {
                next.b = v;
            }
        }
        next.a = ati_3d_combine(ab,
            ati_3d_alpha_arg(ab & 0xf, &cur, &diffuse, &tf, tex),
            ati_3d_alpha_arg((ab >> 4) & 0xf, &cur, &diffuse, &tf, tex),
            ati_3d_alpha_arg((ab >> 8) & 0xf, &cur, &diffuse, &tf, tex));
        cur = next;
    }

    out = cur;
    pix = ati_3d_ld32(c, p);
    if (c->rb3d_cntl & RB3D_ALPHA_BLEND_ENABLE) {
        ATIColor dst = ati_color(pix);
        int v[4];

        for (ch = 0; ch < 4; ch++) {
            int sc = ch == 0 ? cur.r : ch == 1 ? cur.g : ch == 2 ? cur.b :
                     cur.a;
            int dc = ch == 0 ? dst.r : ch == 1 ? dst.g : ch == 2 ? dst.b :
                     dst.a;
            int sf = ati_3d_mul(sc, ati_3d_factor(SRC_BLEND(c->blendcntl),
                                                 ch, &cur, &dst));
            int df = ati_3d_mul(dc, ati_3d_factor(DST_BLEND(c->blendcntl),
                                                 ch, &cur, &dst));

            switch (COMB_FCN(c->blendcntl)) {
            case 2:
            case 3:
                v[ch] = ati_3d_clamp(sf - df);
                break;
            case 4:
                v[ch] = MIN(sc, dc);
                break;
            case 5:
                v[ch] = MAX(sc, dc);
                break;
            case 6:
            case 7:
                v[ch] = ati_3d_clamp(df - sf);
                break;
            default:
                v[ch] = ati_3d_clamp(sf + df);
                break;
            }
        }
        out = (ATIColor) { v[0], v[1], v[2], v[3] };
    }
    if (c->rb3d_cntl & RB3D_PLANE_MASK_ENABLE) {
        uint32_t o = (uint32_t)out.a << 24 | out.r << 16 | out.g << 8 | out.b;

        ati_3d_st32(c, p, (o & c->planemask) | (pix & ~c->planemask));
    } else {
        ati_3d_st32(c, p, (uint32_t)out.a << 24 | out.r << 16 | out.g << 8 |
                    out.b);
    }
}

static float ati_3d_edge(const ATI3DVertex *a, const ATI3DVertex *b,
                         float x, float y)
{
    return (b->x - a->x) * (y - a->y) - (b->y - a->y) * (x - a->x);
}

/* Pixels whose centre is on a top or left edge belong to the triangle */
static bool ati_3d_top_left(const ATI3DVertex *a, const ATI3DVertex *b)
{
    return (a->y == b->y && b->x < a->x) || b->y < a->y;
}

static void ati_3d_triangle(ATI3DCtx *c, const ATI3DVertex *v0,
                            const ATI3DVertex *v1, const ATI3DVertex *v2)
{
    float area = ati_3d_edge(v0, v1, v2->x, v2->y);
    int x0, y0, x1, y1, x, y, i;
    float attr[ATTR_NUM];

    if (area == 0.0f) {
        return;
    }
    if (area < 0) {
        const ATI3DVertex *t = v1;

        v1 = v2;
        v2 = t;
        area = -area;
    }
    x0 = MAX((int)floorf(MIN(v0->x, MIN(v1->x, v2->x))), c->clip_x0);
    y0 = MAX((int)floorf(MIN(v0->y, MIN(v1->y, v2->y))), c->clip_y0);
    x1 = MIN((int)ceilf(MAX(v0->x, MAX(v1->x, v2->x))), c->clip_x1 + 1);
    y1 = MIN((int)ceilf(MAX(v0->y, MAX(v1->y, v2->y))), c->clip_y1 + 1);
    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    for (y = y0; y < y1; y++) {
        float py = y + 0.5f;

        for (x = x0; x < x1; x++) {
            float px = x + 0.5f;
            float w0 = ati_3d_edge(v1, v2, px, py);
            float w1 = ati_3d_edge(v2, v0, px, py);
            float w2 = ati_3d_edge(v0, v1, px, py);

            if (w0 < 0 || w1 < 0 || w2 < 0 ||
                (w0 == 0 && !ati_3d_top_left(v1, v2)) ||
                (w1 == 0 && !ati_3d_top_left(v2, v0)) ||
                (w2 == 0 && !ati_3d_top_left(v0, v1))) {
                continue;
            }
            w0 /= area;
            w1 /= area;
            w2 /= area;
            for (i = 0; i < ATTR_NUM; i++) {
                attr[i] = w0 * v0->attr[i] + w1 * v1->attr[i] +
                          w2 * v2->attr[i];
            }
            ati_3d_pixel(c, x, y, attr);
        }
    }
    c->dirty_start = MIN(c->dirty_start, (hwaddr)y0 * c->dst_pitch);
    c->dirty_end = MAX(c->dirty_end, (hwaddr)y1 * c->dst_pitch);
}

static float ati_3d_float(uint32_t v)
{
    union {
        uint32_t i;
        float f;
    } u = { .i = v };

    return u.f;
}

/* The number of dwords a vertex of format `fmt` takes */
static unsigned int ati_3d_vertex_size(uint32_t fmt)
{
    return 2 + !!(fmt & VTX_Z) + !!(fmt & VTX_W0) +
           3 * !!(fmt & VTX_FPCOLOR) + !!(fmt & VTX_FPALPHA) +
           !!(fmt & VTX_PKCOLOR) + 3 * !!(fmt & VTX_FPSPEC) +
           !!(fmt & VTX_FPFOG) + !!(fmt & VTX_PKSPEC) +
           2 * !!(fmt & VTX_ST0) + !!(fmt & VTX_Q0) +
           2 * !!(fmt & VTX_ST1) + !!(fmt & VTX_Q1) +
           2 * !!(fmt & VTX_ST2) + !!(fmt & VTX_Q2) +
           2 * !!(fmt & VTX_ST3) + !!(fmt & VTX_Q3);
}

static void ati_3d_vertex(uint32_t fmt, const uint32_t *d, ATI3DVertex *v)
{
    unsigned int i = 0;

    memset(v, 0, sizeof(*v));
    v->x = ati_3d_float(d[i++]);
    v->y = ati_3d_float(d[i++]);
    i += !!(fmt & VTX_Z) + !!(fmt & VTX_W0);
    v->attr[ATTR_A] = 1.0f;
    if (fmt & VTX_FPCOLOR) {
        v->attr[ATTR_R] = ati_3d_float(d[i++]);
        v->attr[ATTR_G] = ati_3d_float(d[i++]);
        v->attr[ATTR_B] = ati_3d_float(d[i++]);
    }
    if (fmt & VTX_FPALPHA) {
        v->attr[ATTR_A] = ati_3d_float(d[i++]);
    }
    if (fmt & VTX_PKCOLOR) {
        v->attr[ATTR_A] = (d[i] >> 24) / 255.0f;
        v->attr[ATTR_R] = ((d[i] >> 16) & 0xff) / 255.0f;
        v->attr[ATTR_G] = ((d[i] >> 8) & 0xff) / 255.0f;
        v->attr[ATTR_B] = (d[i] & 0xff) / 255.0f;
        i++;
    }
    i += 3 * !!(fmt & VTX_FPSPEC) + !!(fmt & VTX_FPFOG) +
         !!(fmt & VTX_PKSPEC);
    if (fmt & VTX_ST0) {
        v->attr[ATTR_S0] = ati_3d_float(d[i++]);
        v->attr[ATTR_T0] = ati_3d_float(d[i++]);
    }
    i += !!(fmt & VTX_Q0);
    if (fmt & VTX_ST1) {
        v->attr[ATTR_S1] = ati_3d_float(d[i++]);
        v->attr[ATTR_T1] = ati_3d_float(d[i++]);
    }
    i += !!(fmt & VTX_Q1);
    if (fmt & VTX_ST2) {
        v->attr[ATTR_S2] = ati_3d_float(d[i++]);
        v->attr[ATTR_T2] = ati_3d_float(d[i++]);
    }
}

static bool ati_3d_setup_texture(ATIVGAState *s, ATI3DCtx *c, int unit)
{
    ATI3DTexture *t = &c->tex[unit];
    uint32_t fmt = R3D(s, PP_TXFORMAT_0 + unit * PP_TEX_UNIT_STRIDE);
    uint32_t offs = R3D(s, PP_TXOFFSET_0 + unit * PP_TEX_UNIT_STRIDE);
    uint32_t vram;

    t->enabled = c->pp_cntl & (PP_TEX_0_ENABLE << unit);
    if (!t->enabled) {
        return true;
    }
    t->format = fmt;
    switch (TXFORMAT_FORMAT(fmt)) {
    case TXFORMAT_I8:
    case TXFORMAT_RGB332:
        t->bypp = 1;
        break;
    case TXFORMAT_ARGB8888:
        t->bypp = 4;
        break;
    case TXFORMAT_AI88:
    case TXFORMAT_RGB565:
    case TXFORMAT_ARGB1555:
    case TXFORMAT_ARGB4444:
        t->bypp = 2;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "ati_3d: texture format %d\n",
                      TXFORMAT_FORMAT(fmt));
        return false;
    }
    if (fmt & TXFORMAT_NON_POWER2) {
        uint32_t size = R3D(s, PP_TEX_SIZE_0 + unit * PP_TEX_SIZE_STRIDE);

        t->width = (size & 0x7ff) + 1;
        t->height = ((size >> 16) & 0x7ff) + 1;
        t->pitch = (R3D(s, PP_TXPITCH_0 + unit * PP_TEX_SIZE_STRIDE) &
                    0x3fe0) + 32;
        t->unnormalized = true;
    } else {
        t->width = 1 << TXFORMAT_WIDTH_LOG2(fmt);
        t->height = 1 << TXFORMAT_HEIGHT_LOG2(fmt);
        t->pitch = t->width * t->bypp;
        t->unnormalized = false;
    }
    vram = ati_vram_offset(s, offs & ~0x1fU);
    if (vram >= s->vga.vram_size ||
        (uint64_t)vram + (uint64_t)(t->height - 1) * t->pitch +
        t->width * t->bypp > s->vga.vram_size) {
        qemu_log_mask(LOG_GUEST_ERROR, "ati_3d: texture outside vram\n");
        return false;
    }
    t->bits = s->vga.vram_ptr + vram;
    return true;
}

void ati_3d_draw_immd(ATIVGAState *s, const uint32_t *pkt, unsigned int len)
{
    ATI3DCtx c = { .s = s };
    uint32_t fmt, vf, prim, nv, vsize, offs, pitch, tl, br, i;
    ATI3DVertex *v;
    hwaddr vram;
    int height;

    if (len < 2) {
        qemu_log_mask(LOG_GUEST_ERROR, "ati_3d: short 3D_DRAW_IMMD\n");
        return;
    }
    fmt = pkt[0];
    vf = pkt[1];
    prim = VF_PRIM_TYPE(vf);
    nv = VF_NUM_VERTICES(vf);
    vsize = ati_3d_vertex_size(fmt);
    c.pp_cntl = R3D(s, PP_CNTL);
    trace_ati_3d_draw(prim, nv, fmt, c.pp_cntl);
    if (VF_PRIM_WALK(vf) != VF_PRIM_WALK_RING || nv * vsize > len - 2) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ati_3d: %u vertices of %u dwords in %u dwords\n",
                      nv, vsize, len - 2);
        return;
    }

    c.rb3d_cntl = R3D(s, RB3D_CNTL);
    if (RB3D_COLORFORMAT(c.rb3d_cntl) != RB3D_COLORFORMAT_ARGB8888) {
        qemu_log_mask(LOG_UNIMP, "ati_3d: colour format %d\n",
                      RB3D_COLORFORMAT(c.rb3d_cntl));
        return;
    }
    c.big_endian = s->vga.big_endian_fb;
    c.vertex_color = fmt & (VTX_FPCOLOR | VTX_FPALPHA | VTX_PKCOLOR);
    c.solid = R3D(s, RE_SOLID_COLOR);
    c.blendcntl = R3D(s, RB3D_BLENDCNTL);
    c.planemask = R3D(s, RB3D_PLANEMASK);
    for (i = 0; i < ATI_3D_TEX_UNITS; i++) {
        if (!ati_3d_setup_texture(s, &c, i)) {
            return;
        }
    }

    offs = R3D(s, RB3D_COLOROFFSET) & ~0xfU;
    pitch = R3D(s, RB3D_COLORPITCH) & 0x3ff8;
    tl = s->regs.re_top_left;
    br = R3D(s, RE_WIDTH_HEIGHT);
    vram = ati_vram_offset(s, offs);
    c.dst_pitch = pitch * 4;
    if (!c.dst_pitch || vram >= s->vga.vram_size) {
        qemu_log_mask(LOG_GUEST_ERROR, "ati_3d: bad colour buffer\n");
        return;
    }
    c.dst = s->vga.vram_ptr + vram;
    c.clip_x0 = tl & 0x7ff;
    c.clip_y0 = (tl >> 16) & 0x7ff;
    c.clip_x1 = MIN(br & 0x7ff, pitch - 1);
    height = (s->vga.vram_size - vram) / c.dst_pitch;
    c.clip_y1 = MIN((int)((br >> 16) & 0x7ff), height - 1);
    c.dirty_start = HWADDR_MAX;
    c.dirty_end = 0;

    v = g_new(ATI3DVertex, nv + 1);
    for (i = 0; i < nv; i++) {
        ati_3d_vertex(fmt, pkt + 2 + i * vsize, &v[i]);
    }
    switch (prim) {
    case VF_PRIM_TRI_LIST:
        for (i = 0; i + 2 < nv; i += 3) {
            ati_3d_triangle(&c, &v[i], &v[i + 1], &v[i + 2]);
        }
        break;
    case VF_PRIM_TRI_FAN:
        for (i = 1; i + 1 < nv; i++) {
            ati_3d_triangle(&c, &v[0], &v[i], &v[i + 1]);
        }
        break;
    case VF_PRIM_TRI_STRIP:
        for (i = 0; i + 2 < nv; i++) {
            ati_3d_triangle(&c, &v[i], &v[i + 1], &v[i + 2]);
        }
        break;
    case VF_PRIM_RECT_LIST:
        /* Three corners of each rectangle; the fourth completes it */
        for (i = 0; i + 2 < nv; i += 3) {
            ATI3DVertex d = v[i + 2];
            int k;

            d.x = v[i].x + v[i + 2].x - v[i + 1].x;
            d.y = v[i].y + v[i + 2].y - v[i + 1].y;
            for (k = 0; k < ATTR_NUM; k++) {
                d.attr[k] = v[i].attr[k] + v[i + 2].attr[k] -
                            v[i + 1].attr[k];
            }
            ati_3d_triangle(&c, &v[i], &v[i + 1], &v[i + 2]);
            ati_3d_triangle(&c, &v[i], &v[i + 2], &d);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "ati_3d: primitive type %u\n", prim);
        break;
    }
    g_free(v);

    if (c.dirty_start < c.dirty_end) {
        hwaddr end = MIN(vram + c.dirty_end, s->vga.vram_size);

        memory_region_set_dirty(&s->vga.vram, vram + c.dirty_start,
                                end - vram - c.dirty_start);
    }
}
