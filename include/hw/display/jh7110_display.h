/*
 * StarFive JH7110 display output
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_DISPLAY_JH7110_DISPLAY_H
#define HW_DISPLAY_JH7110_DISPLAY_H

#include "hw/core/sysbus.h"
#include "hw/display/edid.h"
#include "hw/misc/axp15060.h"
#include "qom/object.h"
#include "ui/console.h"

#define TYPE_JH7110_DISPLAY "jh7110-display"
OBJECT_DECLARE_SIMPLE_TYPE(JH7110DisplayState, JH7110_DISPLAY)

/* The order of the memory regions */
enum {
    JH7110_DISPLAY_SYSCRG,
    JH7110_DISPLAY_SYSGPIO,
    JH7110_DISPLAY_PMU,
    JH7110_DISPLAY_DC8200,
    JH7110_DISPLAY_HDMI,
    JH7110_DISPLAY_VOUTCRG,
    JH7110_DISPLAY_NUM_REGIONS,
};

#define JH7110_SYSCRG_REGS      (0x318 / 4)
#define JH7110_SYSGPIO_REGS     (0x2b8 / 4)
#define JH7110_VOUTCRG_REGS     (0x50 / 4)
#define JH7110_DC8200_REGS      (0x2900 / 4)
#define JH7110_HDMI_REGS        0x200

typedef struct JH7110Plane {
    uint32_t base;
    uint32_t stride;
    uint32_t size;
    uint32_t config;
    uint32_t top_left;
    uint32_t bottom_right;
    uint32_t config_ex;
} JH7110Plane;

struct JH7110DisplayState {
    SysBusDevice parent_obj;

    MemoryRegion iomem[JH7110_DISPLAY_NUM_REGIONS];
    AXP15060State *pmic;
    QemuConsole *con;
    MemoryRegionSection fb;
    qemu_edid_info edid_info;
    uint8_t edid[256];
    bool connected;

    uint32_t syscrg[JH7110_SYSCRG_REGS];
    uint32_t sysgpio[JH7110_SYSGPIO_REGS];
    uint32_t voutcrg[JH7110_VOUTCRG_REGS];
    uint32_t dc[JH7110_DC8200_REGS];
    uint8_t hdmi[JH7110_HDMI_REGS];
    uint32_t pmu_on;
    uint32_t pmu_off;
    uint32_t pmu_state;
    uint8_t pmu_step;
    uint8_t ddc_pos;
    int64_t ddc_ready;
    bool ddc_valid;
    JH7110Plane plane;

    /* What the screen shows now */
    uint32_t cols;
    uint32_t rows;
    uint32_t shown_base;
    uint32_t shown_stride;
    bool invalidate;
    const char *reason;
};

#endif
