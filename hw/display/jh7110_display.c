/*
 * StarFive JH7110 display output: a Verisilicon DC8200 display controller, an
 * Innosilicon HDMI transmitter with its PHY, and what they need from the rest
 * of the chip, which are clocks, resets, a power domain and pins.
 *
 * The first output of the controller with its primary plane is modeled, and
 * HDMI as the only connector. There is a picture only when software has done
 * everything that the hardware needs. Run with -d guest_errors to see what is
 * missing. Blocks without power, clock or with an active reset do not answer,
 * which stops the bus of the chip. Here the access fails.
 *
 * See drivers/gpu/drm/verisilicon, drivers/clk/starfive, and
 * drivers/pmdomain/starfive in Linux for the registers, and
 * drivers/phy/rockchip/phy-rockchip-inno-hdmi.c for a relative of the PHY.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "exec/target_page.h"
#include "hw/core/qdev-properties.h"
#include "hw/display/jh7110_display.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "framebuffer.h"

/* Clocks have a register each: a gate, a source and a divider */
#define CLK_ENABLE              BIT(31)
#define CLK_MUX(x)              extract32(x, 24, 4)
#define CLK_DIV(x)              extract32(x, 0, 24)

#define SYSCLK_VOUT_SRC         58
#define SYSCLK_VOUT_AXI         59
#define SYSCLK_NOC_DISP_AXI     60
#define SYSCLK_VOUT_TOP_AHB     61
#define SYSCLK_VOUT_TOP_AXI     62
#define SYSRST_ASSERT           (0x2f8 / 4)
#define SYSRST_STATUS           (0x308 / 4)
#define SYSRST_NOC_DISP_AXI     26
#define SYSRST_VOUT_TOP_SRC     43

#define VOUTCLK_APB             0
#define VOUTCLK_DC8200_PIX      1
#define VOUTCLK_DC8200_AXI      4
#define VOUTCLK_DC8200_CORE     5
#define VOUTCLK_DC8200_AHB      6
#define VOUTCLK_DC8200_PIX0     7
#define VOUTCLK_HDMI_SYS        17
#define VOUTRST_ASSERT          (0x48 / 4)
#define VOUTRST_STATUS          (0x4c / 4)
#define VOUTRST_DC8200_AXI      0
#define VOUTRST_DC8200_AHB      1
#define VOUTRST_DC8200_CORE     2
#define VOUTRST_HDMI_TX         9

#define PLL2_HZ                 1188000000ULL
#define OSC_HZ                  24000000ULL

/* Pins */
#define GPIO_DOEN               0x000
#define GPIO_DOUT               0x040
#define GPIO_DIN                0x080
#define GPIO_IN                 0x118
#define GPIO_PADCFG             0x120
#define PADCFG_IE               BIT(0)
#define GPOUT_HDMI_DDC_SCL      11
#define GPOUT_HDMI_DDC_SDA      12
#define GPOEN_DISABLE           1
#define GPOEN_HDMI_DDC_SCL      3
#define GPOEN_HDMI_DDC_SDA      4
#define GPI_HDMI_DDC_SCL        6
#define GPI_HDMI_DDC_SDA        7
#define GPI_HDMI_HPD            8
#define PIN_HDMI_SCL            0
#define PIN_HDMI_SDA            1
#define PIN_HDMI_HPD            15

/* Power domains */
#define PMU_TURN_ON             0x0c
#define PMU_TURN_OFF            0x10
#define PMU_ENCOURAGE           0x44
#define PMU_STATE               0x80
#define PMU_DOMAIN_VOUT         BIT(4)
#define PMU_DOMAINS             0x7f

/* Display controller */
#define DC_IRQ_ACK              0x0010
#define DC_MODEL                0x0020
#define DC_REVISION             0x0024
#define DC_CUSTOMER             0x0030
#define DC_FB_ADDRESS           0x1400
#define DC_FB_STRIDE            0x1408
#define DC_PANEL_CONFIG         0x1418
#define DC_HSIZE                0x1430
#define DC_HSYNC                0x1438
#define DC_VSIZE                0x1440
#define DC_VSYNC                0x1448
#define DC_LOCATION             0x1450
#define DC_DPI_CONFIG           0x14b8
#define DC_FB_CONFIG            0x1518
#define DC_FB_SIZE              0x1810
#define DC_FB_CONFIG_EX         0x1cc0
#define DC_PANEL_START          0x1ccc
#define DC_DP_CONFIG            0x1cd0
#define DC_FB_TOP_LEFT          0x24d8
#define DC_FB_BOTTOM_RIGHT      0x24e0
#define DC_PANEL_CONFIG_EX      0x2518

#define PANEL_CONFIG_NEEDED     0x1111  /* data enable, data, clock, running */
#define FB_COMMIT               BIT(12)
#define FB_ENABLE               BIT(13)
#define FB_OUTPUT1              BIT(19)
#define FB_FMT(x)               extract32(x, 26, 6)
#define FB_FMT_X8R8G8B8         5
#define FB_FMT_A8R8G8B8         6
#define SYNC_ENABLE             BIT(30)
#define DPI_RGB888              5

/* HDMI, in numbers of registers */
#define HDMI_SYS_CTRL           0x00
#define   SYS_NOT_RST_ANALOG    BIT(6)
#define   SYS_NOT_RST_DIGITAL   BIT(5)
#define   SYS_REG_CLK_SYS       BIT(2)
#define   SYS_POWER_OFF         BIT(1)
#define HDMI_VIDEO_TIMING       0x08
#define   TIMING_EXTERNAL       BIT(0)
#define HDMI_HTOTAL             0x09
#define HDMI_HBLANK             0x0b
#define HDMI_HDELAY             0x0d
#define HDMI_HDURATION          0x0f
#define HDMI_VTOTAL             0x11
#define HDMI_VBLANK             0x13
#define HDMI_VDELAY             0x14
#define HDMI_VDURATION          0x15
#define HDMI_DDC_FREQ           0x4b
#define HDMI_EDID_SEGMENT       0x4d
#define HDMI_EDID_WORD          0x4e
#define HDMI_EDID_FIFO_OFFSET   0x4f
#define HDMI_EDID_FIFO          0x50
#define HDMI_INT_STATUS1        0xc1
#define   INT_EDID_READY        BIT(2)
#define HDMI_STATUS             0xc8
#define   STATUS_HOTPLUG        BIT(7)
#define HDMI_PHY_SYNC           0xce
#define HDMI_PRE_PLL            0x1a0
#define HDMI_PRE_PREDIV         0x1a1
#define HDMI_PRE_FBDIV          0x1a2
#define HDMI_TMDS_DIV           0x1a4
#define HDMI_PCLK_DIV_AB        0x1a5
#define HDMI_PCLK_DIV_CD        0x1a6
#define HDMI_PRE_LOCK           0x1a9
#define HDMI_POST_PLL           0x1aa
#define HDMI_POST_LOCK          0x1af
#define HDMI_BIAS               0x1b0
#define HDMI_TMDS_DRIVER        0x1b2
#define HDMI_LDO                0x1b4
#define HDMI_SERIALIZER         0x1be
#define HDMI_RX_SENSE           0x1cc
#define HDMI_PRE_FRAC           0x1d1

#define MIN_PIXELS         64

/*
 * Clocks, resets and power
 */
static bool clk_on(const uint32_t *regs, unsigned int n)
{
    return regs[n] & CLK_ENABLE;
}

static bool in_reset(const uint32_t *assert_regs, unsigned int n)
{
    return assert_regs[n / 32] & (1u << (n % 32));
}

/* Does the part of the chip with all display blocks work? */
static const char *vout_off(JH7110DisplayState *s)
{
    if (!(s->pmu_state & PMU_DOMAIN_VOUT)) {
        return "the power domain is off";
    }
    if (!clk_on(s->syscrg, SYSCLK_VOUT_TOP_AHB) ||
        !clk_on(s->syscrg, SYSCLK_VOUT_SRC)) {
        return "vout_src or vout_top_ahb is off";
    }
    if (in_reset(&s->syscrg[SYSRST_ASSERT], SYSRST_VOUT_TOP_SRC)) {
        return "vout is in reset";
    }
    return NULL;
}

static const char *dc_off(JH7110DisplayState *s)
{
    const char *why = vout_off(s);

    if (why) {
        return why;
    }
    if (!clk_on(s->voutcrg, VOUTCLK_DC8200_AHB)) {
        return "dc8200_ahb is off";
    }
    if (in_reset(&s->voutcrg[VOUTRST_ASSERT], VOUTRST_DC8200_AHB)) {
        return "the registers of the DC8200 are in reset";
    }
    return NULL;
}

static const char *hdmi_off(JH7110DisplayState *s)
{
    const char *why = vout_off(s);

    if (why) {
        return why;
    }
    if (!clk_on(s->voutcrg, VOUTCLK_HDMI_SYS)) {
        return "hdmi_tx_sys is off";
    }
    if (!CLK_DIV(s->voutcrg[VOUTCLK_APB])) {
        return "the APB clock has no divider";
    }
    if (in_reset(&s->voutcrg[VOUTRST_ASSERT], VOUTRST_HDMI_TX)) {
        return "HDMI is in reset";
    }
    return NULL;
}

static bool hdmi_supplied(JH7110DisplayState *s)
{
    return !s->pmic || (axp15060_aldo_mv(s->pmic, 3) == 1800 &&
                        axp15060_aldo_mv(s->pmic, 5) == 900);
}

/*
 * The PLL before the TMDS encoder makes the clocks for pixels and for TMDS
 * characters, the one behind it serializes.
 */
static bool pre_pll_locked(JH7110DisplayState *s)
{
    unsigned int fbdiv = (s->hdmi[HDMI_PRE_FBDIV] & 0xf) << 8 |
                         s->hdmi[HDMI_PRE_FBDIV + 1];

    return hdmi_supplied(s) && (s->hdmi[HDMI_BIAS] & BIT(2)) &&
           !(s->hdmi[HDMI_PRE_PLL] & 1) &&
           (s->hdmi[HDMI_PRE_PREDIV] & 0x3f) && fbdiv;
}

static bool post_pll_locked(JH7110DisplayState *s)
{
    return pre_pll_locked(s) && !(s->hdmi[HDMI_POST_PLL] & 1) &&
           (s->hdmi[HDMI_POST_PLL + 1] & 0x1f) && s->hdmi[HDMI_POST_PLL + 2];
}

static void pre_pll_rates(JH7110DisplayState *s, uint64_t *pixel,
                          uint64_t *tmds)
{
    static const uint8_t tmds_a[] = { 1, 2, 3, 5 };
    const uint8_t *r = s->hdmi;
    uint64_t fbdiv = (r[HDMI_PRE_FBDIV] & 0xf) << 8 | r[HDMI_PRE_FBDIV + 1];
    uint64_t frac = 0, vco;
    unsigned int a, b, d;

    /* Two bits switch the fraction off */
    if (!(r[HDMI_PRE_FBDIV] & 0x30)) {
        frac = r[HDMI_PRE_FRAC] << 16 | r[HDMI_PRE_FRAC + 1] << 8 |
               r[HDMI_PRE_FRAC + 2];
    }
    vco = (OSC_HZ * fbdiv + ((OSC_HZ * frac) >> 24)) /
          (r[HDMI_PRE_PREDIV] & 0x3f);

    a = r[HDMI_PCLK_DIV_AB] & 0x1f;
    b = extract32(r[HDMI_PCLK_DIV_AB], 5, 2) + 2;
    d = r[HDMI_PCLK_DIV_CD] & 0x1f;
    *pixel = a && d ? vco / ((a == 1 ? b : a) * d * 2) : 0;
    *tmds = vco / (tmds_a[extract32(r[HDMI_TMDS_DIV], 4, 2)] * 4 <<
                   extract32(r[HDMI_TMDS_DIV], 0, 2));
}

static bool hotplug(JH7110DisplayState *s)
{
    const uint8_t *in = (const uint8_t *)s->sysgpio + GPIO_DIN;
    const uint8_t *oen = (const uint8_t *)s->sysgpio + GPIO_DOEN;

    return s->connected && in[GPI_HDMI_HPD] == PIN_HDMI_HPD + 2 &&
           oen[PIN_HDMI_HPD] == GPOEN_DISABLE &&
           (s->sysgpio[GPIO_PADCFG / 4 + PIN_HDMI_HPD] & PADCFG_IE);
}

static bool ddc_pins(JH7110DisplayState *s)
{
    const uint8_t *in = (const uint8_t *)s->sysgpio + GPIO_DIN;
    const uint8_t *oen = (const uint8_t *)s->sysgpio + GPIO_DOEN;
    const uint8_t *out = (const uint8_t *)s->sysgpio + GPIO_DOUT;
    const uint32_t *pad = &s->sysgpio[GPIO_PADCFG / 4];

    return out[PIN_HDMI_SCL] == GPOUT_HDMI_DDC_SCL &&
           out[PIN_HDMI_SDA] == GPOUT_HDMI_DDC_SDA &&
           oen[PIN_HDMI_SCL] == GPOEN_HDMI_DDC_SCL &&
           oen[PIN_HDMI_SDA] == GPOEN_HDMI_DDC_SDA &&
           in[GPI_HDMI_DDC_SCL] == PIN_HDMI_SCL + 2 &&
           in[GPI_HDMI_DDC_SDA] == PIN_HDMI_SDA + 2 &&
           (pad[PIN_HDMI_SCL] & pad[PIN_HDMI_SDA] & PADCFG_IE);
}

/*
 * The picture
 */
static bool close_to(uint64_t a, uint64_t b)
{
    return a > b - b / 200 && a < b + b / 200;
}

/* What the HDMI transmitter has been told about the timing */
static bool same_timing(JH7110DisplayState *s)
{
    const uint8_t *r = s->hdmi;
    uint32_t hsize = s->dc[DC_HSIZE / 4], hsync = s->dc[DC_HSYNC / 4];
    uint32_t vsize = s->dc[DC_VSIZE / 4], vsync = s->dc[DC_VSYNC / 4];
    unsigned int htotal = extract32(hsize, 16, 15);
    unsigned int vtotal = extract32(vsize, 16, 15);
    unsigned int hstart = extract32(hsync, 0, 15);
    unsigned int vstart = extract32(vsync, 0, 15);

    if (!(r[HDMI_VIDEO_TIMING] & TIMING_EXTERNAL)) {
        /* Then it takes what comes from the controller */
        return true;
    }
    return lduw_le_p(r + HDMI_HTOTAL) == htotal &&
           lduw_le_p(r + HDMI_HBLANK) == htotal - extract32(hsize, 0, 15) &&
           lduw_le_p(r + HDMI_HDELAY) == htotal - hstart &&
           lduw_le_p(r + HDMI_HDURATION) == extract32(hsync, 15, 15) - hstart &&
           lduw_le_p(r + HDMI_VTOTAL) == vtotal &&
           r[HDMI_VBLANK] == vtotal - extract32(vsize, 0, 15) &&
           r[HDMI_VDELAY] == vtotal - vstart &&
           r[HDMI_VDURATION] == extract32(vsync, 15, 15) - vstart;
}

/* Returns why there is no picture, or NULL */
static const char *no_picture(JH7110DisplayState *s)
{
    const uint32_t *dc = s->dc;
    const char *why = dc_off(s);
    uint32_t pix0 = s->voutcrg[VOUTCLK_DC8200_PIX0];
    uint64_t pixel, tmds, rate, frame;
    unsigned int width, height;

    if (!why) {
        why = hdmi_off(s);
    }
    if (why) {
        return why;
    }
    if (!clk_on(s->syscrg, SYSCLK_VOUT_TOP_AXI) ||
        !clk_on(s->syscrg, SYSCLK_NOC_DISP_AXI) ||
        !CLK_DIV(s->syscrg[SYSCLK_VOUT_AXI]) ||
        in_reset(&s->syscrg[SYSRST_ASSERT], SYSRST_NOC_DISP_AXI)) {
        return "the way to the memory is closed";
    }
    if (!clk_on(s->voutcrg, VOUTCLK_DC8200_AXI) ||
        !clk_on(s->voutcrg, VOUTCLK_DC8200_CORE) ||
        in_reset(&s->voutcrg[VOUTRST_ASSERT], VOUTRST_DC8200_AXI) ||
        in_reset(&s->voutcrg[VOUTRST_ASSERT], VOUTRST_DC8200_CORE)) {
        return "the DC8200 has no clock or is in reset";
    }
    if (!(pix0 & CLK_ENABLE)) {
        return "dc8200_pix0 is off";
    }

    if (!hdmi_supplied(s)) {
        return "HDMI does not have its 0.9 V and 1.8 V";
    }
    if (!pre_pll_locked(s) || !post_pll_locked(s)) {
        return "the PLLs of the HDMI PHY are not locked";
    }
    if ((s->hdmi[HDMI_SYS_CTRL] & (SYS_NOT_RST_ANALOG | SYS_NOT_RST_DIGITAL |
                                   SYS_POWER_OFF)) !=
        (SYS_NOT_RST_ANALOG | SYS_NOT_RST_DIGITAL)) {
        return "HDMI is off";
    }
    if ((s->hdmi[HDMI_LDO] & 7) != 7 ||
        (s->hdmi[HDMI_SERIALIZER] & 0x70) != 0x70 ||
        (s->hdmi[HDMI_TMDS_DRIVER] & 0x8f) != 0x8f) {
        return "the outputs of the HDMI PHY are off";
    }
    if (!(s->hdmi[HDMI_PHY_SYNC] & 1)) {
        return "the HDMI PHY is not synchronized";
    }
    pre_pll_rates(s, &pixel, &tmds);
    if (!close_to(tmds, pixel)) {
        return "the clocks for pixels and TMDS are different";
    }
    rate = CLK_MUX(pix0) ? pixel :
           PLL2_HZ / MAX(CLK_DIV(s->voutcrg[VOUTCLK_DC8200_PIX]), 1);
    if (!close_to(rate, pixel)) {
        return "the DC8200 has another pixel clock than HDMI";
    }

    if (!(dc[DC_PANEL_START / 4] & 1) ||
        (dc[DC_PANEL_CONFIG / 4] & PANEL_CONFIG_NEEDED) !=
        PANEL_CONFIG_NEEDED) {
        return "the first output of the DC8200 is off";
    }
    if (dc[DC_DPI_CONFIG / 4] != DPI_RGB888 ||
        (dc[DC_DP_CONFIG / 4] & BIT(3))) {
        return "the output of the DC8200 is not RGB888";
    }
    if (!(dc[DC_HSYNC / 4] & dc[DC_VSYNC / 4] & SYNC_ENABLE) ||
        !same_timing(s)) {
        return "the timing of DC8200 and HDMI is different";
    }
    width = extract32(dc[DC_HSIZE / 4], 0, 15);
    height = extract32(dc[DC_VSIZE / 4], 0, 15);
    frame = (uint64_t)extract32(dc[DC_HSIZE / 4], 16, 15) *
            extract32(dc[DC_VSIZE / 4], 16, 15);
    if (width < MIN_PIXELS || height < MIN_PIXELS || !frame ||
        pixel / frame < 49 || pixel / frame > 76) {
        return "monitors do not show this timing";
    }

    if (!(s->plane.config_ex & FB_ENABLE) ||
        (s->plane.config_ex & FB_OUTPUT1)) {
        return "the primary plane is off";
    }
    if ((FB_FMT(s->plane.config) != FB_FMT_X8R8G8B8 &&
         FB_FMT(s->plane.config) != FB_FMT_A8R8G8B8) ||
        (s->plane.config & 0x03fff900)) {
        return "this format of the plane is not implemented";
    }
    if (s->plane.top_left || s->plane.size != (width | height << 15) ||
        s->plane.bottom_right != s->plane.size ||
        s->plane.stride < width * 4) {
        return "the plane does not cover the screen";
    }
    return s->connected ? NULL : "no monitor";
}

static void draw_line(void *opaque, uint8_t *dst, const uint8_t *src,
                      int width, int deststep)
{
    uint32_t *to = (uint32_t *)dst;

    while (width--) {
        *to++ = ldl_le_p(src) | 0xff000000;
        src += 4;
    }
}

static void jh7110_display_invalidate(void *opaque)
{
    JH7110DisplayState *s = opaque;

    s->invalidate = true;
}

static bool jh7110_display_update(void *opaque)
{
    JH7110DisplayState *s = opaque;
    const char *why = no_picture(s);
    DisplaySurface *surface;
    uint32_t cols, rows;
    int first = 0, last = 0;

    if (why != s->reason) {
        s->reason = why;
        s->invalidate = true;
        if (why && (s->pmu_state & PMU_DOMAIN_VOUT)) {
            qemu_log_mask(LOG_GUEST_ERROR, "jh7110-display: no picture, %s\n",
                          why);
        }
    }
    if (why) {
        if (s->invalidate) {
            qemu_console_set_surface(s->con, NULL);
            s->invalidate = false;
            s->cols = 0;
        }
        return true;
    }

    cols = extract32(s->plane.size, 0, 15);
    rows = extract32(s->plane.size, 15, 15);
    if (cols != s->cols || rows != s->rows) {
        qemu_console_resize(s->con, cols, rows);
        s->invalidate = true;
    }
    if (s->invalidate || s->plane.base != s->shown_base ||
        s->plane.stride != s->shown_stride) {
        framebuffer_update_memory_section(&s->fb, get_system_memory(),
                                          s->plane.base, rows,
                                          s->plane.stride);
        s->cols = cols;
        s->rows = rows;
        s->shown_base = s->plane.base;
        s->shown_stride = s->plane.stride;
        s->invalidate = true;
    }
    surface = qemu_console_surface(s->con);
    framebuffer_update_display(surface, &s->fb, cols, rows, s->plane.stride,
                               surface_stride(surface), 0, s->invalidate,
                               draw_line, s, &first, &last);
    if (first >= 0) {
        qemu_console_update(s->con, 0, first, cols, last - first + 1);
    }
    s->invalidate = false;
    return true;
}

static const GraphicHwOps jh7110_display_ops = {
    .invalidate = jh7110_display_invalidate,
    .gfx_update = jh7110_display_update,
};

/*
 * Registers
 */
static MemTxResult no_answer(const char *block, const char *why, hwaddr addr)
{
    qemu_log_mask(LOG_GUEST_ERROR, "jh7110-display: access to %s+0x%"
                  HWADDR_PRIx ", but %s\n", block, addr, why);
    return MEMTX_ERROR;
}

static MemTxResult syscrg_read(void *opaque, hwaddr addr, uint64_t *data,
                               unsigned size, MemTxAttrs attrs)
{
    JH7110DisplayState *s = opaque;
    unsigned int n = addr / 4;

    if (n >= SYSRST_STATUS && n < JH7110_SYSCRG_REGS) {
        *data = ~s->syscrg[n - SYSRST_STATUS + SYSRST_ASSERT];
    } else {
        *data = n < JH7110_SYSCRG_REGS ? s->syscrg[n] : 0;
    }
    return MEMTX_OK;
}

static MemTxResult syscrg_write(void *opaque, hwaddr addr, uint64_t data,
                                unsigned size, MemTxAttrs attrs)
{
    JH7110DisplayState *s = opaque;

    if (addr / 4 < SYSRST_STATUS) {
        s->syscrg[addr / 4] = data;
    }
    return MEMTX_OK;
}

static MemTxResult sysgpio_read(void *opaque, hwaddr addr, uint64_t *data,
                                unsigned size, MemTxAttrs attrs)
{
    JH7110DisplayState *s = opaque;

    if (addr == GPIO_IN) {
        *data = s->connected &&
                (s->sysgpio[GPIO_PADCFG / 4 + PIN_HDMI_HPD] & PADCFG_IE) ?
                BIT(PIN_HDMI_HPD) : 0;
    } else {
        *data = addr / 4 < JH7110_SYSGPIO_REGS ?
                le32_to_cpu(s->sysgpio[addr / 4]) : 0;
    }
    return MEMTX_OK;
}

static MemTxResult sysgpio_write(void *opaque, hwaddr addr, uint64_t data,
                                 unsigned size, MemTxAttrs attrs)
{
    JH7110DisplayState *s = opaque;

    if (addr / 4 < JH7110_SYSGPIO_REGS) {
        s->sysgpio[addr / 4] = cpu_to_le32(data);
    }
    return MEMTX_OK;
}

static MemTxResult pmu_read(void *opaque, hwaddr addr, uint64_t *data,
                            unsigned size, MemTxAttrs attrs)
{
    JH7110DisplayState *s = opaque;

    switch (addr) {
    case PMU_TURN_ON:
        *data = s->pmu_on;
        break;
    case PMU_TURN_OFF:
        *data = s->pmu_off;
        break;
    case PMU_STATE:
        *data = s->pmu_state;
        break;
    default:
        *data = 0;
        break;
    }
    return MEMTX_OK;
}

static void vout_reset(JH7110DisplayState *s);

static MemTxResult pmu_write(void *opaque, hwaddr addr, uint64_t data,
                             unsigned size, MemTxAttrs attrs)
{
    static const uint8_t steps[2][3] = {
        { 0xff, 0x05, 0x50 }, { 0xff, 0x0a, 0xa0 }
    };
    JH7110DisplayState *s = opaque;

    switch (addr) {
    case PMU_TURN_ON:
        s->pmu_on = data & PMU_DOMAINS;
        break;
    case PMU_TURN_OFF:
        s->pmu_off = data & PMU_DOMAINS;
        break;
    case PMU_ENCOURAGE:
        /* Three bytes in a row switch domains on, and three others off */
        if (data == 0xff) {
            s->pmu_step = 1;
        } else if (s->pmu_step == 1 && data == steps[0][1]) {
            s->pmu_step = 2;
        } else if (s->pmu_step == 1 && data == steps[1][1]) {
            s->pmu_step = 3;
        } else {
            if (s->pmu_step == 2 && data == steps[0][2]) {
                s->pmu_state |= s->pmu_on;
            } else if (s->pmu_step == 3 && data == steps[1][2]) {
                s->pmu_state &= ~s->pmu_off;
                if (!(s->pmu_state & PMU_DOMAIN_VOUT)) {
                    vout_reset(s);
                }
            }
            s->pmu_step = 0;
        }
        break;
    }
    return MEMTX_OK;
}

static MemTxResult voutcrg_read(void *opaque, hwaddr addr, uint64_t *data,
                                unsigned size, MemTxAttrs attrs)
{
    JH7110DisplayState *s = opaque;
    const char *why = vout_off(s);
    unsigned int n = addr / 4;

    if (why) {
        return no_answer("voutcrg", why, addr);
    }
    if (n == VOUTRST_STATUS) {
        *data = ~s->voutcrg[VOUTRST_ASSERT] & 0xfff;
    } else {
        *data = n < JH7110_VOUTCRG_REGS ? s->voutcrg[n] : 0;
    }
    return MEMTX_OK;
}

static MemTxResult voutcrg_write(void *opaque, hwaddr addr, uint64_t data,
                                 unsigned size, MemTxAttrs attrs)
{
    JH7110DisplayState *s = opaque;
    const char *why = vout_off(s);

    if (why) {
        return no_answer("voutcrg", why, addr);
    }
    if (addr / 4 < VOUTRST_STATUS) {
        s->voutcrg[addr / 4] = data;
    }
    return MEMTX_OK;
}

static MemTxResult dc_read(void *opaque, hwaddr addr, uint64_t *data,
                           unsigned size, MemTxAttrs attrs)
{
    JH7110DisplayState *s = opaque;
    const char *why = dc_off(s);

    if (why) {
        return no_answer("dc8200", why, addr);
    }
    switch (addr) {
    case DC_MODEL:
        *data = 0x8200;
        break;
    case DC_REVISION:
        *data = 0x5720;
        break;
    case DC_CUSTOMER:
        *data = 0x30e;
        break;
    case DC_IRQ_ACK:
        /* Interrupts are not implemented */
        *data = 0;
        break;
    default:
        *data = addr / 4 < JH7110_DC8200_REGS ? s->dc[addr / 4] : 0;
        break;
    }
    return MEMTX_OK;
}

static MemTxResult dc_write(void *opaque, hwaddr addr, uint64_t data,
                            unsigned size, MemTxAttrs attrs)
{
    JH7110DisplayState *s = opaque;
    const char *why = dc_off(s);

    if (why) {
        return no_answer("dc8200", why, addr);
    }
    if (addr / 4 >= JH7110_DC8200_REGS) {
        return MEMTX_OK;
    }
    s->dc[addr / 4] = data;
    if (addr == DC_FB_CONFIG_EX && (data & FB_COMMIT)) {
        s->plane = (JH7110Plane) {
            .base = s->dc[DC_FB_ADDRESS / 4],
            .stride = s->dc[DC_FB_STRIDE / 4],
            .size = s->dc[DC_FB_SIZE / 4],
            .config = s->dc[DC_FB_CONFIG / 4],
            .top_left = s->dc[DC_FB_TOP_LEFT / 4],
            .bottom_right = s->dc[DC_FB_BOTTOM_RIGHT / 4],
            .config_ex = data,
        };
    }
    return MEMTX_OK;
}

/* A command of the monitor for 128 bytes has come to its end */
static bool ddc_done(JH7110DisplayState *s)
{
    return s->ddc_ready &&
           qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= s->ddc_ready;
}

static void ddc_start(JH7110DisplayState *s)
{
    uint8_t ctrl = s->hdmi[HDMI_SYS_CTRL];

    s->ddc_ready = 0;
    s->ddc_valid = false;
    s->ddc_pos = 0;
    if ((ctrl & (SYS_NOT_RST_ANALOG | SYS_NOT_RST_DIGITAL | SYS_POWER_OFF)) !=
        (SYS_NOT_RST_ANALOG | SYS_NOT_RST_DIGITAL) ||
        !((ctrl & SYS_REG_CLK_SYS) || pre_pll_locked(s)) ||
        !lduw_le_p(&s->hdmi[HDMI_DDC_FREQ]) || !hdmi_supplied(s)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "jh7110-display: HDMI is not ready to read the EDID\n");
        return;
    }
    if (!ddc_pins(s)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "jh7110-display: no pins for the EDID\n");
        return;
    }
    if (s->connected) {
        /* 100 kHz */
        s->ddc_ready = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 12 * SCALE_MS;
    }
}

static MemTxResult hdmi_read(void *opaque, hwaddr addr, uint64_t *data,
                             unsigned size, MemTxAttrs attrs)
{
    JH7110DisplayState *s = opaque;
    const char *why = hdmi_off(s);
    unsigned int n = addr / 4, offset;

    if (why) {
        return no_answer("hdmi", why, addr);
    }
    if (n >= JH7110_HDMI_REGS) {
        *data = 0;
        return MEMTX_OK;
    }
    *data = s->hdmi[n];
    switch (n) {
    case HDMI_EDID_FIFO:
        offset = s->hdmi[HDMI_EDID_SEGMENT] * 256 +
                 (s->hdmi[HDMI_EDID_WORD] & 0x80) + s->ddc_pos;
        *data = (s->ddc_valid || ddc_done(s)) && offset < sizeof(s->edid) ?
                s->edid[offset] : 0;
        s->ddc_pos = (s->ddc_pos + 1) & 0x7f;
        break;
    case HDMI_INT_STATUS1:
        *data |= ddc_done(s) ? INT_EDID_READY : 0;
        break;
    case HDMI_STATUS:
        *data = (*data & ~STATUS_HOTPLUG) | (hotplug(s) ? STATUS_HOTPLUG : 0);
        break;
    case HDMI_PRE_LOCK:
        *data = pre_pll_locked(s);
        break;
    case HDMI_POST_LOCK:
        *data = post_pll_locked(s);
        break;
    }
    return MEMTX_OK;
}

static MemTxResult hdmi_write(void *opaque, hwaddr addr, uint64_t data,
                              unsigned size, MemTxAttrs attrs)
{
    JH7110DisplayState *s = opaque;
    const char *why = hdmi_off(s);
    unsigned int n = addr / 4;

    if (why) {
        return no_answer("hdmi", why, addr);
    }
    if (n >= JH7110_HDMI_REGS) {
        return MEMTX_OK;
    }
    switch (n) {
    case HDMI_INT_STATUS1:
        if ((data & INT_EDID_READY) && ddc_done(s)) {
            /* The flag goes, but the data stays */
            s->ddc_ready = 0;
            s->ddc_valid = true;
        }
        return MEMTX_OK;
    case HDMI_EDID_FIFO_OFFSET:
        s->ddc_pos = data & 0x7f;
        break;
    }
    s->hdmi[n] = data;
    if (n == HDMI_EDID_SEGMENT) {
        ddc_start(s);
    }
    return MEMTX_OK;
}

#define REGION_OPS(name)                                                    \
    static const MemoryRegionOps name ## _ops = {                           \
        .read_with_attrs = name ## _read,                                   \
        .write_with_attrs = name ## _write,                                 \
        .endianness = DEVICE_LITTLE_ENDIAN,                                 \
        .valid = { .min_access_size = 4, .max_access_size = 4 },            \
        .impl = { .min_access_size = 4, .max_access_size = 4 },             \
    }

REGION_OPS(syscrg);
REGION_OPS(sysgpio);
REGION_OPS(pmu);
REGION_OPS(voutcrg);
REGION_OPS(dc);
REGION_OPS(hdmi);

/*
 * The device
 */
static void vout_reset(JH7110DisplayState *s)
{
    memset(s->voutcrg, 0, sizeof(s->voutcrg));
    memset(s->dc, 0, sizeof(s->dc));
    memset(s->hdmi, 0, sizeof(s->hdmi));
    memset(&s->plane, 0, sizeof(s->plane));
    s->voutcrg[VOUTCLK_APB] = 4;
    s->voutcrg[VOUTCLK_DC8200_PIX] = 4;
    s->voutcrg[VOUTRST_ASSERT] = 0xfff;
    s->hdmi[HDMI_SYS_CTRL] = SYS_POWER_OFF;
    s->hdmi[HDMI_PRE_PLL] = 1;
    s->hdmi[HDMI_POST_PLL] = 1;
    s->ddc_ready = 0;
    s->ddc_valid = false;
    s->ddc_pos = 0;
}

static void jh7110_display_reset_hold(Object *obj, ResetType type)
{
    JH7110DisplayState *s = JH7110_DISPLAY(obj);
    unsigned int i;

    memset(s->syscrg, 0, sizeof(s->syscrg));
    /* The boot loader has started everything except for the display */
    for (i = 0; i < SYSRST_ASSERT; i++) {
        s->syscrg[i] = CLK_ENABLE | 1;
    }
    for (i = SYSCLK_VOUT_SRC; i <= SYSCLK_VOUT_TOP_AXI + 2; i++) {
        s->syscrg[i] = 0;
    }
    s->syscrg[SYSCLK_VOUT_AXI] = 2;
    s->syscrg[SYSRST_ASSERT] = 1u << SYSRST_NOC_DISP_AXI;
    s->syscrg[SYSRST_ASSERT + 1] = 1u << (SYSRST_VOUT_TOP_SRC - 32);

    memset(s->sysgpio, 0, sizeof(s->sysgpio));
    memset(s->sysgpio, GPOEN_DISABLE, GPIO_DOUT);

    s->pmu_on = 0;
    s->pmu_off = 0;
    s->pmu_step = 0;
    s->pmu_state = 0x3;                 /* system and CPU */
    vout_reset(s);
    s->invalidate = true;
}

static void jh7110_display_realize(DeviceState *dev, Error **errp)
{
    static const struct {
        const char *name;
        const MemoryRegionOps *ops;
        uint64_t size;
    } regions[JH7110_DISPLAY_NUM_REGIONS] = {
        [JH7110_DISPLAY_SYSCRG] = { "jh7110.syscrg", &syscrg_ops, 0x10000 },
        [JH7110_DISPLAY_SYSGPIO] = { "jh7110.sysgpio", &sysgpio_ops, 0x10000 },
        [JH7110_DISPLAY_PMU] = { "jh7110.pmu", &pmu_ops, 0x10000 },
        [JH7110_DISPLAY_DC8200] = { "jh7110.dc8200", &dc_ops, 0x2900 },
        [JH7110_DISPLAY_HDMI] = { "jh7110.hdmi", &hdmi_ops, 0x4000 },
        [JH7110_DISPLAY_VOUTCRG] = { "jh7110.voutcrg", &voutcrg_ops, 0x10000 },
    };
    JH7110DisplayState *s = JH7110_DISPLAY(dev);

    for (int i = 0; i < JH7110_DISPLAY_NUM_REGIONS; i++) {
        memory_region_init_io(&s->iomem[i], OBJECT(s), regions[i].ops, s,
                              regions[i].name, regions[i].size);
        sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem[i]);
    }
    qemu_edid_generate(s->edid, sizeof(s->edid), &s->edid_info);
    s->con = qemu_graphic_console_create(dev, 0, &jh7110_display_ops, s);
}

static int jh7110_display_post_load(void *opaque, int version_id)
{
    jh7110_display_invalidate(opaque);
    return 0;
}

static const VMStateDescription vmstate_jh7110_plane = {
    .name = "jh7110-plane",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(base, JH7110Plane),
        VMSTATE_UINT32(stride, JH7110Plane),
        VMSTATE_UINT32(size, JH7110Plane),
        VMSTATE_UINT32(config, JH7110Plane),
        VMSTATE_UINT32(top_left, JH7110Plane),
        VMSTATE_UINT32(bottom_right, JH7110Plane),
        VMSTATE_UINT32(config_ex, JH7110Plane),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_jh7110_display = {
    .name = TYPE_JH7110_DISPLAY,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = jh7110_display_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(syscrg, JH7110DisplayState, JH7110_SYSCRG_REGS),
        VMSTATE_UINT32_ARRAY(sysgpio, JH7110DisplayState, JH7110_SYSGPIO_REGS),
        VMSTATE_UINT32_ARRAY(voutcrg, JH7110DisplayState, JH7110_VOUTCRG_REGS),
        VMSTATE_UINT32_ARRAY(dc, JH7110DisplayState, JH7110_DC8200_REGS),
        VMSTATE_UINT8_ARRAY(hdmi, JH7110DisplayState, JH7110_HDMI_REGS),
        VMSTATE_UINT32(pmu_on, JH7110DisplayState),
        VMSTATE_UINT32(pmu_off, JH7110DisplayState),
        VMSTATE_UINT32(pmu_state, JH7110DisplayState),
        VMSTATE_UINT8(pmu_step, JH7110DisplayState),
        VMSTATE_UINT8(ddc_pos, JH7110DisplayState),
        VMSTATE_INT64(ddc_ready, JH7110DisplayState),
        VMSTATE_BOOL(ddc_valid, JH7110DisplayState),
        VMSTATE_STRUCT(plane, JH7110DisplayState, 1, vmstate_jh7110_plane,
                       JH7110Plane),
        VMSTATE_END_OF_LIST()
    }
};

static const Property jh7110_display_properties[] = {
    DEFINE_PROP_LINK("pmic", JH7110DisplayState, pmic, TYPE_AXP15060,
                     AXP15060State *),
    DEFINE_PROP_BOOL("connected", JH7110DisplayState, connected, true),
    DEFINE_EDID_PROPERTIES(JH7110DisplayState, edid_info),
};

static void jh7110_display_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "StarFive JH7110 display output";
    dc->realize = jh7110_display_realize;
    dc->vmsd = &vmstate_jh7110_display;
    dc->user_creatable = false;
    RESETTABLE_CLASS(oc)->phases.hold = jh7110_display_reset_hold;
    device_class_set_props(dc, jh7110_display_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo jh7110_display_types[] = {
    {
        .name = TYPE_JH7110_DISPLAY,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(JH7110DisplayState),
        .class_init = jh7110_display_class_init,
    },
};

DEFINE_TYPES(jh7110_display_types)
