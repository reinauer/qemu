/*
 * QEMU model of the SPARCserver 1000 (sun4d), with one system board
 *
 * Copyright (c) 2026 Stefan Reinauer
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Interrupts take this way: a device raises an SBus level for its slot. The
 * SBI keeps that in its interrupt state and sends a message to one CPU. The
 * bus watcher (BW) of the CPU notes the number of the SBI for the level, and
 * the cache controller (CC) makes the interrupt pending. Software clears all
 * three, and the SBI sends another message if the device still has its line up.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "target/sparc/cpu.h"
#include "exec/target_page.h"
#include "hw/char/escc.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/or-irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/misc/unimp.h"
#include "hw/net/lance.h"
#include "hw/nvram/chrp_nvram.h"
#include "hw/nvram/fw_cfg.h"
#include "hw/nvram/sun_nvram.h"
#include "hw/rtc/m48t59.h"
#include "hw/scsi/esp.h"
#include "hw/sparc/sparc32_dma.h"
#include "hw/sparc/sun4m_iommu.h"
#include "net/net.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "elf.h"

/* A board has two CPUs. Their numbers for the bus are 0 and 8. */
#define SUN4D_CPUS          2

#define SUN4D_ECSR          0xf00000000ULL  /* + CPU << 27 */
#define SUN4D_CC            0x001f00000ULL
#define SUN4D_MODULE        0x001c00000ULL
#define SUN4D_CSR           0xfe0000000ULL  /* + CPU << 23 */
#define SUN4D_LOCAL_BB      0xff0000000ULL
#define SUN4D_LOCAL_BW      0xffff00000ULL
#define SUN4D_BB_SIZE       0x00800000
#define SUN4D_BW_SIZE       0x4000
#define SUN4D_XPT           0xf02000000ULL
#define SUN4D_XPT_SIZE      0x10000
#define SUN4D_SBI           0xf02800000ULL
#define SUN4D_SBUS          0x800000000ULL
#define SUN4D_CFG_ADDR      0xd00000510ULL

#define SUN4D_PROM_SIZE     (1 * MiB)
#define SUN4D_PROM_VADDR    0xffd00000
#define SUN4D_MACHINE_ID    96
#define SUN4D_ESCC_CLOCK    4915200

#define KERNEL_LOAD_ADDR    0x00004000
#define CMDLINE_ADDR        0x007ff000
#define INITRD_LOAD_ADDR    0x00800000

#define TICK_NS             500
#define TICK_SHIFT          9
#define TICK_REACHED        0x80000000

#define TYPE_SUN4D_SYSTEM "sun4d-system"
OBJECT_DECLARE_SIMPLE_TYPE(Sun4dSystem, SUN4D_SYSTEM)

typedef struct Sun4dCpu Sun4dCpu;

typedef struct Sun4dTimer {
    Sun4dCpu *cpu;
    QEMUTimer *timer;
    int64_t start;
    uint32_t limit, ctrl;
    uint8_t pil;
    bool reached;
} Sun4dTimer;

struct Sun4dCpu {
    Sun4dSystem *system;
    SPARCCPU *core;
    MemoryRegion cc, module, bw;
    uint16_t latched;       /* one bit for each PIL */
    uint16_t mask;
    uint32_t cc_control;
    uint32_t sbis[8];       /* one bit for each SBI, by SBus level */
    uint32_t bw_control;
    Sun4dTimer timer[2];
};

struct Sun4dSystem {
    SysBusDevice parent_obj;

    Sun4dCpu cpu[SUN4D_CPUS];
    unsigned int num_cpus;
    MemoryRegion local_bw, sbi, status, xpt;
    uint16_t lines;         /* from the boot bus, by PIL */
    uint32_t sbi_lines, sbi_state, sbi_target;
    uint32_t sbi_regs[16];
    uint8_t leds;
};

static const uint8_t sbus_pil[8] = { 0, 2, 3, 5, 7, 9, 11, 13 };

static void sun4d_update_cpu(Sun4dCpu *c)
{
    CPUState *cs = CPU(c->core);
    CPUSPARCState *env = &c->core->env;

    env->pil_in = (c->latched | c->system->lines) & ~c->mask & 0xfffe;
    if (env->pil_in) {
        cs->halted = 0;
        cpu_check_irqs(env);
        qemu_cpu_kick(cs);
    } else {
        cpu_check_irqs(env);
    }
}

static void sun4d_update_all(Sun4dSystem *s)
{
    for (unsigned int i = 0; i < s->num_cpus; i++) {
        sun4d_update_cpu(&s->cpu[i]);
    }
}

/* Timers of the bus watcher */

static uint32_t sun4d_timer_ticks(uint32_t limit)
{
    return ((limit & ~TICK_REACHED) >> TICK_SHIFT) - 1;
}

static void sun4d_timer_start(Sun4dTimer *t)
{
    t->start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (sun4d_timer_ticks(t->limit) + 1 > 1) {
        timer_mod(t->timer, t->start +
                  (int64_t)sun4d_timer_ticks(t->limit) * TICK_NS);
    } else {
        timer_del(t->timer);
    }
}

static void sun4d_timer_expired(void *opaque)
{
    Sun4dTimer *t = opaque;

    t->start += (int64_t)sun4d_timer_ticks(t->limit) * TICK_NS;
    timer_mod(t->timer, t->start +
              (int64_t)sun4d_timer_ticks(t->limit) * TICK_NS);
    t->reached = true;
    t->cpu->latched |= 1 << t->pil;
    sun4d_update_cpu(t->cpu);
}

static uint32_t sun4d_timer_read(Sun4dTimer *t, unsigned int reg)
{
    uint32_t val;

    switch (reg) {
    case 0x0: /* limit, clears the condition */
        val = t->limit | (t->reached ? TICK_REACHED : 0);
        t->reached = false;
        return val;
    case 0x4:
    case 0x10: /* counter */
        val = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->start) / TICK_NS + 1;
        return (val << TICK_SHIFT & ~TICK_REACHED) |
               (t->reached ? TICK_REACHED : 0);
    case 0xc:
        return t->ctrl;
    default:
        return t->limit;
    }
}

static void sun4d_timer_write(Sun4dTimer *t, unsigned int reg, uint32_t val)
{
    switch (reg) {
    case 0x0:
        t->limit = val & ~TICK_REACHED;
        t->reached = false;
        sun4d_timer_start(t);
        break;
    case 0x8: /* limit that does not restart the counter */
        t->limit = val & ~TICK_REACHED;
        if (sun4d_timer_ticks(t->limit) + 1 > 1) {
            timer_mod(t->timer, t->start +
                      (int64_t)sun4d_timer_ticks(t->limit) * TICK_NS);
        } else {
            timer_del(t->timer);
        }
        break;
    case 0xc:
        t->ctrl = val;
        break;
    }
}

/* Bus watcher */

static uint64_t sun4d_bw_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun4dCpu *c = opaque;

    switch (addr) {
    case 0x1000:
        return c->bw_control;
    case 0x1040 ... 0x107f:
        /* The low half of a double word, or the first half word of it */
        return size == 2 && (addr & 7) ? 0 : c->sbis[(addr >> 3) & 7];
    case 0x2000 ... 0x2013:
        return sun4d_timer_read(&c->timer[0], addr & 0x1f);
    case 0x3000 ... 0x3013:
        return sun4d_timer_read(&c->timer[1], addr & 0x1f);
    default:
        qemu_log_mask(LOG_UNIMP, "sun4d: read of BW register %"
                      HWADDR_PRIx "\n", addr);
        return 0;
    }
}

static void sun4d_bw_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    Sun4dCpu *c = opaque;

    switch (addr) {
    case 0x1000:
        c->bw_control = val;
        break;
    case 0x1080 ... 0x10bf:
        c->sbis[(addr >> 3) & 7] &= ~val;
        break;
    case 0x2000 ... 0x2013:
        sun4d_timer_write(&c->timer[0], addr & 0x1f, val);
        break;
    case 0x3000 ... 0x3013:
        sun4d_timer_write(&c->timer[1], addr & 0x1f, val);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "sun4d: write of BW register %"
                      HWADDR_PRIx "\n", addr);
        break;
    }
}

static const MemoryRegionOps sun4d_bw_ops = {
    .read = sun4d_bw_read,
    .write = sun4d_bw_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* A CPU sees its own bus watcher at a fixed address */
static Sun4dCpu *sun4d_this_cpu(Sun4dSystem *s)
{
    return &s->cpu[current_cpu ? current_cpu->cpu_index : 0];
}

static uint64_t sun4d_local_bw_read(void *opaque, hwaddr addr, unsigned size)
{
    return sun4d_bw_read(sun4d_this_cpu(opaque), addr, size);
}

static void sun4d_local_bw_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
    sun4d_bw_write(sun4d_this_cpu(opaque), addr, val, size);
}

static const MemoryRegionOps sun4d_local_bw_ops = {
    .read = sun4d_local_bw_read,
    .write = sun4d_local_bw_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* Interrupt registers of the cache controller */

static uint64_t sun4d_cc_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun4dCpu *c = opaque;

    switch (addr & ~7) {
    case 0x400:
        return (c->latched | c->system->lines) & 0xffff;
    case 0x500:
        return c->mask;
    case 0xa00:
        return c->cc_control;
    default:
        qemu_log_mask(LOG_UNIMP, "sun4d: read of CC register %"
                      HWADDR_PRIx "\n", addr);
        return 0;
    }
}

static void sun4d_cc_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    Sun4dCpu *c = opaque;
    Sun4dSystem *s = c->system;

    switch (addr & ~7) {
    case 0x500:
        c->mask = val;
        sun4d_update_cpu(c);
        break;
    case 0x600:
        c->latched &= ~val;
        sun4d_update_cpu(c);
        break;
    case 0x700: /* interrupt for one CPU, or all */
        for (unsigned int i = 0; i < s->num_cpus; i++) {
            if ((val & 0x80000000) || extract32(val, 23, 8) == i << 3) {
                s->cpu[i].latched |= (val & 0x7fff) << 1;
                sun4d_update_cpu(&s->cpu[i]);
            }
        }
        break;
    case 0xa00:
        c->cc_control = val;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "sun4d: write of CC register %"
                      HWADDR_PRIx "\n", addr);
        break;
    }
}

static const MemoryRegionOps sun4d_cc_ops = {
    .read = sun4d_cc_read,
    .write = sun4d_cc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

/*
 * The reset register of the cache controller. The hardware only resets the
 * module, and the firmware takes care of the rest. Here the machine restarts.
 */
static uint64_t sun4d_module_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void sun4d_module_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    if ((addr & ~7) == 0xc00 && val) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}

static const MemoryRegionOps sun4d_module_ops = {
    .read = sun4d_module_read,
    .write = sun4d_module_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

/* SBI, the SBus interface of the io-unit */

static void sun4d_sbi_send(Sun4dSystem *s)
{
    uint32_t new_state = s->sbi_lines & ~s->sbi_state;
    unsigned int cpu = extract32(s->sbi_target, 3, 5);

    s->sbi_state |= new_state;
    if (cpu >= s->num_cpus) {
        return;
    }
    for (unsigned int level = 1; level < 8; level++) {
        if (extract32(new_state, level * 4, 4)) {
            s->cpu[cpu].sbis[level] |= 1;
            s->cpu[cpu].latched |= 1 << sbus_pil[level];
        }
    }
    sun4d_update_cpu(&s->cpu[cpu]);
}

static uint64_t sun4d_sbi_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun4dSystem *s = opaque;

    switch (addr) {
    case 0x30:
        return s->sbi_state;
    case 0x34:
        return s->sbi_target;
    default:
        return addr < 0x40 ? s->sbi_regs[addr >> 2] : 0;
    }
}

static void sun4d_sbi_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    Sun4dSystem *s = opaque;

    switch (addr) {
    case 0x00: /* component ID */
        break;
    case 0x30:
        s->sbi_state &= ~val;
        sun4d_sbi_send(s);
        break;
    case 0x34:
        s->sbi_target = val;
        break;
    default:
        if (addr < 0x40) {
            s->sbi_regs[addr >> 2] = val;
        }
        break;
    }
}

static const MemoryRegionOps sun4d_sbi_ops = {
    .read = sun4d_sbi_read,
    .write = sun4d_sbi_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void sun4d_set_sbus_irq(void *opaque, int irq, int level)
{
    Sun4dSystem *s = opaque;

    s->sbi_lines = deposit32(s->sbi_lines, irq, 1, level != 0);
    sun4d_sbi_send(s);
}

static void sun4d_set_bootbus_irq(void *opaque, int pil, int level)
{
    Sun4dSystem *s = opaque;

    s->lines = deposit32(s->lines, pil, 1, level != 0);
    sun4d_update_all(s);
}

/* Status registers on the boot bus, from 0x100000 on, and the LEDs */

static uint64_t sun4d_status_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun4dSystem *s = opaque;

    switch (addr) {
    case 0x40000: /* number of this CPU for the bus */
        return (sun4d_this_cpu(s) - s->cpu) << 3;
    case 0x1e0000:
        return s->leds;
    default:
        return 0;
    }
}

static void sun4d_status_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    Sun4dSystem *s = opaque;

    switch (addr) {
    case 0x1e0000:
        s->leds = val;
        break;
    }
}

static const MemoryRegionOps sun4d_status_ops = {
    .read = sun4d_status_read,
    .write = sun4d_status_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 1 },
};

static void sun4d_system_reset_hold(Object *obj, ResetType type)
{
    Sun4dSystem *s = SUN4D_SYSTEM(obj);

    for (unsigned int i = 0; i < SUN4D_CPUS; i++) {
        Sun4dCpu *c = &s->cpu[i];

        c->latched = 0;
        c->mask = 0;            /* an interrupt starts the other CPUs */
        c->cc_control = 0;
        c->bw_control = 0;
        memset(c->sbis, 0, sizeof(c->sbis));
        for (unsigned int j = 0; j < 2; j++) {
            timer_del(c->timer[j].timer);
            c->timer[j].limit = 0;
            c->timer[j].ctrl = 0;
            c->timer[j].reached = false;
        }
    }
    s->sbi_state = 0;
    s->sbi_target = 0;
    memset(s->sbi_regs, 0, sizeof(s->sbi_regs));
    s->sbi_regs[0] = 0x10ed107d;
    s->leds = 0;
}

static void sun4d_system_init(Object *obj)
{
    Sun4dSystem *s = SUN4D_SYSTEM(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    for (unsigned int i = 0; i < SUN4D_CPUS; i++) {
        Sun4dCpu *c = &s->cpu[i];

        c->system = s;
        memory_region_init_io(&c->cc, obj, &sun4d_cc_ops, c, "sun4d.cc",
                              0x1000);
        memory_region_init_io(&c->bw, obj, &sun4d_bw_ops, c, "sun4d.bw",
                              SUN4D_BW_SIZE);
        memory_region_init_io(&c->module, obj, &sun4d_module_ops, c,
                              "sun4d.module", 0x1000);
        sysbus_init_mmio(sbd, &c->cc);
        sysbus_init_mmio(sbd, &c->module);
        sysbus_init_mmio(sbd, &c->bw);
        for (unsigned int j = 0; j < 2; j++) {
            c->timer[j].cpu = c;
            c->timer[j].pil = j ? 10 : 14;
            c->timer[j].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                             sun4d_timer_expired, &c->timer[j]);
        }
    }
    memory_region_init_io(&s->local_bw, obj, &sun4d_local_bw_ops, s,
                          "sun4d.local-bw", SUN4D_BW_SIZE);
    sysbus_init_mmio(sbd, &s->local_bw);
    memory_region_init_io(&s->sbi, obj, &sun4d_sbi_ops, s, "sun4d.sbi",
                          0x1000);
    sysbus_init_mmio(sbd, &s->sbi);
    memory_region_init_io(&s->status, obj, &sun4d_status_ops, s,
                          "sun4d.status", 0x1e0001);
    sysbus_init_mmio(sbd, &s->status);

    qdev_init_gpio_in_named(DEVICE(obj), sun4d_set_sbus_irq, "sbus", 32);
    qdev_init_gpio_in_named(DEVICE(obj), sun4d_set_bootbus_irq, "bootbus", 16);
}

static void sun4d_system_class_init(ObjectClass *oc, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    rc->phases.hold = sun4d_system_reset_hold;
    /* Reason: needs the CPUs of the board */
    DEVICE_CLASS(oc)->user_creatable = false;
}

/*
 * The IOMMU of the io-unit has its page table in memory of its own, and maps
 * the last 64 MB. The format of the entries is that of sun4m.
 */
#define TYPE_SUN4D_IOUNIT "sun4d-iounit"

static void sun4d_iounit_reset(DeviceState *dev)
{
    IOMMUState *s = SUN4M_IOMMU(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->iostart = 0xfffffffffc000000ULL;
    s->regs[1] = SUN4D_XPT >> 4;
}

static void sun4d_iounit_class_init(ObjectClass *oc, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), sun4d_iounit_reset);
}

/* The Ethernet chip only reaches the memory of the lebuffer */
#define LEBUFFER_SIZE 0x20000

static void lebuffer_read(void *opaque, hwaddr addr, uint8_t *buf, int len,
                          int do_bswap)
{
    uint8_t *ram = opaque;

    if (!do_bswap) {
        addr &= ~1;
        len &= ~1;
    }
    for (int i = 0; i < len; i++) {
        buf[do_bswap ? i : i ^ 1] = ram[(addr + i) % LEBUFFER_SIZE];
    }
}

static void lebuffer_write(void *opaque, hwaddr addr, uint8_t *buf, int len,
                           int do_bswap)
{
    uint8_t *ram = opaque;

    if (!do_bswap) {
        addr &= ~1;
        len &= ~1;
    }
    for (int i = 0; i < len; i++) {
        ram[(addr + i) % LEBUFFER_SIZE] = buf[do_bswap ? i : i ^ 1];
    }
}

/* Machine */

static void sun4d_cpu_reset(void *opaque)
{
    cpu_reset(CPU(opaque));
}

static uint64_t translate_prom(void *opaque, uint64_t addr)
{
    return addr + SUN4D_ECSR - SUN4D_PROM_VADDR;
}

static uint64_t translate_kernel(void *opaque, uint64_t addr)
{
    return addr - 0xf0000000ULL;
}

static void sun4d_load_prom(const char *name)
{
    g_autofree char *file = qemu_find_file(QEMU_FILE_TYPE_BIOS,
                                           name ?: "openbios-sparc32");
    int size = -1;

    if (file) {
        size = load_elf(file, NULL, translate_prom, NULL, NULL, NULL, NULL,
                        NULL, ELFDATA2MSB, EM_SPARC, 0, 0);
        if (size < 0) {
            size = load_image_targphys(file, SUN4D_ECSR, SUN4D_PROM_SIZE, NULL);
        }
    }
    if (size < 0 || size > SUN4D_PROM_SIZE) {
        error_report("could not load prom");
        exit(1);
    }
}

static DeviceState *sun4d_escc(hwaddr base, bool keyboard, qemu_irq irq)
{
    DeviceState *dev = qdev_new(TYPE_ESCC);
    DeviceState *gate = qdev_new(TYPE_OR_IRQ);
    SysBusDevice *s = SYS_BUS_DEVICE(dev);

    qdev_prop_set_uint32(dev, "disabled",
                         keyboard && !current_machine->enable_graphics);
    qdev_prop_set_uint32(dev, "frequency", SUN4D_ESCC_CLOCK);
    qdev_prop_set_uint32(dev, "it_shift", 1);
    qdev_prop_set_chr(dev, "chrB", keyboard ? NULL : serial_hd(1));
    qdev_prop_set_chr(dev, "chrA", keyboard ? NULL : serial_hd(0));
    qdev_prop_set_uint32(dev, "chnBtype", keyboard ? escc_mouse : escc_serial);
    qdev_prop_set_uint32(dev, "chnAtype", keyboard ? escc_kbd : escc_serial);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_mmio_map(s, 0, base);

    object_property_set_int(OBJECT(gate), "num-lines", 2, &error_fatal);
    qdev_realize_and_unref(gate, NULL, &error_fatal);
    sysbus_connect_irq(s, 0, qdev_get_gpio_in(gate, 0));
    sysbus_connect_irq(s, 1, qdev_get_gpio_in(gate, 1));
    qdev_connect_gpio_out(gate, 0, irq);
    return dev;
}

static void sun4d_boot_set(void *opaque, const char *order, Error **errp)
{
    fw_cfg_modify_i16(opaque, FW_CFG_BOOT_DEVICE, order[0]);
}

static void ss1000_machine_init(MachineState *machine)
{
    MemoryRegion *mem = get_system_memory();
    MemoryRegion *mr;
    Sun4dSystem *system;
    DeviceState *dev, *esp, *espdma, *iounit, *sysdev;
    SysBusDevice *s;
    SysBusESPState *esps;
    NICInfo *nd;
    MACAddr mac = { };
    FWCfgState *fw_cfg;
    uint8_t nvram[0x1ff0] = { };
    long kernel_size = 0, initrd_size = 0;
    int end;

    sysdev = qdev_new(TYPE_SUN4D_SYSTEM);
    system = SUN4D_SYSTEM(sysdev);
    system->num_cpus = machine->smp.cpus;

    for (unsigned int i = 0; i < machine->smp.cpus; i++) {
        SPARCCPU *cpu = SPARC_CPU(object_new(machine->cpu_type));

        qemu_register_reset(sun4d_cpu_reset, cpu);
        object_property_set_bool(OBJECT(cpu), "start-powered-off", i != 0,
                                 &error_abort);
        qdev_realize_and_unref(DEVICE(cpu), NULL, &error_fatal);
        cpu_sparc_set_id(&cpu->env, i);
        cpu->env.prom_addr = SUN4D_LOCAL_BB;
        system->cpu[i].core = cpu;
    }

    s = SYS_BUS_DEVICE(sysdev);
    sysbus_realize_and_unref(s, &error_fatal);
    for (unsigned int i = 0; i < machine->smp.cpus; i++) {
        hwaddr ecsr = SUN4D_ECSR + ((hwaddr)i << 27);

        sysbus_mmio_map(s, i * 3, ecsr + SUN4D_CC);
        sysbus_mmio_map(s, i * 3 + 1, ecsr + SUN4D_MODULE);
        sysbus_mmio_map(s, i * 3 + 2, SUN4D_CSR + ((hwaddr)i << 23));
    }
    sysbus_mmio_map(s, SUN4D_CPUS * 3, SUN4D_LOCAL_BW);
    sysbus_mmio_map(s, SUN4D_CPUS * 3 + 1, SUN4D_SBI);
    sysbus_mmio_map(s, SUN4D_CPUS * 3 + 2, SUN4D_ECSR + 0x100000);

    memory_region_add_subregion(mem, 0, machine->ram);

    /* Boot bus, once by board and once for the CPU that looks at it */
    mr = g_new(MemoryRegion, 1);
    memory_region_init_rom(mr, NULL, "sun4d.prom", SUN4D_PROM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(mem, SUN4D_ECSR, mr);
    sun4d_load_prom(machine->firmware);

    sun4d_escc(SUN4D_ECSR + 0x200000, false,
               qdev_get_gpio_in_named(sysdev, "bootbus", 12));
    sun4d_escc(SUN4D_ECSR + 0x240000, true,
               qdev_get_gpio_in_named(sysdev, "bootbus", 12));

    dev = qdev_new("sysbus-m48t08");
    qdev_prop_set_int32(dev, "base-year", 1968);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, SUN4D_ECSR + 0x280000);

    mr = g_new(MemoryRegion, 1);
    memory_region_init_alias(mr, NULL, "sun4d.local-bootbus", mem, SUN4D_ECSR,
                             SUN4D_BB_SIZE);
    memory_region_add_subregion(mem, SUN4D_LOCAL_BB, mr);

    /* io-unit */
    mr = g_new(MemoryRegion, 1);
    memory_region_init_ram(mr, NULL, "sun4d.xpt", SUN4D_XPT_SIZE,
                           &error_fatal);
    memory_region_add_subregion(mem, SUN4D_XPT, mr);
    iounit = qdev_new(TYPE_SUN4D_IOUNIT);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(iounit), &error_fatal);

    espdma = qdev_new(TYPE_SPARC32_ESPDMA_DEVICE);
    object_property_set_link(OBJECT(espdma), "iommu", OBJECT(iounit),
                             &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(espdma), &error_fatal);
    esp = DEVICE(object_resolve_path_component(OBJECT(espdma), "esp"));
    sysbus_connect_irq(SYS_BUS_DEVICE(esp), 0, qdev_get_gpio_in(espdma, 0));
    qdev_connect_gpio_out(espdma, 0, qdev_get_gpio_in(esp, 0));
    qdev_connect_gpio_out(espdma, 1, qdev_get_gpio_in(esp, 1));
    sysbus_connect_irq(SYS_BUS_DEVICE(espdma), 0,
                       qdev_get_gpio_in_named(sysdev, "sbus", 3 * 4));
    sysbus_mmio_map(SYS_BUS_DEVICE(espdma), 0, SUN4D_SBUS + 0x81000);
    sysbus_mmio_map(SYS_BUS_DEVICE(esp), 0, SUN4D_SBUS + 0x80000);
    esps = SYSBUS_ESP(esp);
    scsi_bus_legacy_handle_cmdline(&esps->esp.bus);

    mr = g_new(MemoryRegion, 1);
    memory_region_init_ram(mr, NULL, "sun4d.lebuffer", LEBUFFER_SIZE,
                           &error_fatal);
    memory_region_add_subregion(mem, SUN4D_SBUS + 0x40000, mr);
    dev = qdev_new(TYPE_LANCE);
    nd = qemu_find_nic_info("lance", true, NULL);
    if (nd) {
        qdev_set_nic_properties(dev, nd);
        mac = nd->macaddr;
    } else {
        qemu_macaddr_default_if_unset(&mac);
        qdev_prop_set_macaddr(dev, "mac", mac.a);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    SYSBUS_PCNET(dev)->state.phys_mem_read = lebuffer_read;
    SYSBUS_PCNET(dev)->state.phys_mem_write = lebuffer_write;
    SYSBUS_PCNET(dev)->state.dma_opaque = memory_region_get_ram_ptr(mr);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in_named(sysdev, "sbus", 4 * 4));
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, SUN4D_SBUS + 0x60000);

    if (machine->kernel_filename) {
        kernel_size = load_elf(machine->kernel_filename, NULL, translate_kernel,
                               NULL, NULL, NULL, NULL, NULL, ELFDATA2MSB,
                               EM_SPARC, 0, 0);
        if (kernel_size < 0) {
            kernel_size = load_image_targphys(machine->kernel_filename,
                                KERNEL_LOAD_ADDR,
                                machine->ram_size - KERNEL_LOAD_ADDR, NULL);
        }
        if (kernel_size < 0) {
            error_report("could not load kernel '%s'",
                         machine->kernel_filename);
            exit(1);
        }
        if (machine->initrd_filename) {
            initrd_size = load_image_targphys(machine->initrd_filename,
                                INITRD_LOAD_ADDR,
                                machine->ram_size - INITRD_LOAD_ADDR, NULL);
            if (initrd_size < 0) {
                error_report("could not load initial ram disk '%s'",
                             machine->initrd_filename);
                exit(1);
            }
            for (unsigned int i = 0; i < 64 * TARGET_PAGE_SIZE;
                 i += TARGET_PAGE_SIZE) {
                uint8_t *ptr = rom_ptr(KERNEL_LOAD_ADDR + i, 24);

                if (ptr && ldl_be_p(ptr) == 0x48647253) { /* HdrS */
                    stl_be_p(ptr + 16, INITRD_LOAD_ADDR);
                    stl_be_p(ptr + 20, initrd_size);
                    break;
                }
            }
        }
    }

    end = chrp_nvram_create_system_partition(nvram, 0, 0x1fd0);
    chrp_nvram_create_free_partition(&nvram[end], 0x1fd0 - end);
    Sun_init_header((struct Sun_nvram *)&nvram[0x1fd8], mac.a, 0x80);
    dev = DEVICE(object_resolve_path_type("", "sysbus-m48t08", NULL));
    for (unsigned int i = 0; i < sizeof(nvram); i++) {
        NVRAM_GET_CLASS(dev)->write(NVRAM(dev), i, nvram[i]);
    }

    dev = qdev_new(TYPE_FW_CFG_MEM);
    fw_cfg = FW_CFG(dev);
    qdev_prop_set_uint32(dev, "data_width", 1);
    qdev_prop_set_bit(dev, "dma_enabled", false);
    object_property_add_child(OBJECT(machine), TYPE_FW_CFG, OBJECT(fw_cfg));
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_mmio_map(s, 0, SUN4D_CFG_ADDR);
    sysbus_mmio_map(s, 1, SUN4D_CFG_ADDR + 2);

    fw_cfg_add_i16(fw_cfg, FW_CFG_NB_CPUS, machine->smp.cpus);
    fw_cfg_add_i16(fw_cfg, FW_CFG_MAX_CPUS, machine->smp.max_cpus);
    fw_cfg_add_i64(fw_cfg, FW_CFG_RAM_SIZE, machine->ram_size);
    fw_cfg_add_i16(fw_cfg, FW_CFG_MACHINE_ID, SUN4D_MACHINE_ID);
    fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_ADDR, KERNEL_LOAD_ADDR);
    fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_SIZE, kernel_size);
    if (machine->kernel_cmdline) {
        fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_CMDLINE, CMDLINE_ADDR);
        pstrcpy_targphys("cmdline", CMDLINE_ADDR, TARGET_PAGE_SIZE,
                         machine->kernel_cmdline);
        fw_cfg_add_string(fw_cfg, FW_CFG_CMDLINE_DATA, machine->kernel_cmdline);
        fw_cfg_add_i32(fw_cfg, FW_CFG_CMDLINE_SIZE,
                       strlen(machine->kernel_cmdline) + 1);
    } else {
        fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_CMDLINE, 0);
        fw_cfg_add_i32(fw_cfg, FW_CFG_CMDLINE_SIZE, 0);
    }
    fw_cfg_add_i32(fw_cfg, FW_CFG_INITRD_ADDR, INITRD_LOAD_ADDR);
    fw_cfg_add_i32(fw_cfg, FW_CFG_INITRD_SIZE, initrd_size);
    fw_cfg_add_i16(fw_cfg, FW_CFG_BOOT_DEVICE, machine->boot_config.order[0]);
    qemu_register_boot_set(sun4d_boot_set, fw_cfg);
}

static void ss1000_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Sun4d platform, SPARCserver 1000";
    mc->init = ss1000_machine_init;
    mc->block_default_type = IF_SCSI;
    mc->default_boot_order = "c";
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-SuperSparc-II");
    mc->max_cpus = SUN4D_CPUS;
    mc->default_ram_size = 128 * MiB;
    mc->default_ram_id = "sun4d.ram";
    mc->no_floppy = true;
}

static const TypeInfo sun4d_types[] = {
    {
        .name           = TYPE_SUN4D_SYSTEM,
        .parent         = TYPE_SYS_BUS_DEVICE,
        .instance_size  = sizeof(Sun4dSystem),
        .instance_init  = sun4d_system_init,
        .class_init     = sun4d_system_class_init,
    }, {
        .name           = TYPE_SUN4D_IOUNIT,
        .parent         = TYPE_SUN4M_IOMMU,
        .class_init     = sun4d_iounit_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("SS-1000"),
        .parent         = TYPE_MACHINE,
        .class_init     = ss1000_class_init,
    },
};

DEFINE_TYPES(sun4d_types)
