/*
 * StarFive VisionFive 2 (JH7110), starting after DRAM initialization.
 *
 * See the JH7110 TRM and Linux arch/riscv/boot/dts/starfive/jh7110.dtsi.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "system/address-spaces.h"
#include "system/device_tree.h"
#include "system/system.h"
#include "hw/char/serial-mm.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/cpu/cluster.h"
#include "hw/display/jh7110_display.h"
#include "hw/i2c/designware_i2c.h"
#include "hw/intc/riscv_aclint.h"
#include "hw/intc/sifive_plic.h"
#include "hw/misc/axp15060.h"
#include "hw/misc/sifive_test.h"
#include "hw/misc/unimp.h"
#include "hw/pci-host/gpex.h"
#include "hw/riscv/boot.h"
#include "hw/riscv/fdt-common.h"

#define TYPE_VISIONFIVE2_MACHINE MACHINE_TYPE_NAME("visionfive2")
OBJECT_DECLARE_SIMPLE_TYPE(VisionFive2State, VISIONFIVE2_MACHINE)

#define VF2_HARTS       5
#define VF2_TIMEBASE    4000000
#define VF2_UART_CLK    24000000
#define VF2_UART_IRQ    32
#define VF2_I2C5_IRQ    50
#define VF2_PCIE_IRQ    56
#define VF2_PLIC_NDEV   136

#define VF2_TEST        0x00100000  /* QEMU shutdown and reset */
#define VF2_CLINT       0x02000000
#define VF2_CCACHE      0x02010000
#define VF2_LIM         0x08000000
#define VF2_PLIC        0x0c000000
#define VF2_I2C5        0x12050000
#define VF2_ROM         0x2a000000
#define VF2_DRAM        0x40000000
#define VF2_DRAM_ALIAS  0x440000000ULL

#define VF2_PMIC_ADDR   0x36

static const hwaddr display_regions[JH7110_DISPLAY_NUM_REGIONS] = {
    [JH7110_DISPLAY_SYSCRG] = 0x13020000,
    [JH7110_DISPLAY_SYSGPIO] = 0x13040000,
    [JH7110_DISPLAY_PMU] = 0x17030000,
    [JH7110_DISPLAY_DC8200] = 0x29400000,
    [JH7110_DISPLAY_HDMI] = 0x29590000,
    [JH7110_DISPLAY_VOUTCRG] = 0x295c0000,
};

static const MemMapEntry uart0 = { 0x10000000, 64 * KiB };
static const MemMapEntry ecam = { 0x940000000ULL, 16 * MiB };
static const MemMapEntry mmio32 = { 0x30000000, 128 * MiB };
static const MemMapEntry mmio64 = { 0x900000000ULL, GiB };

struct VisionFive2State {
    MachineState parent_obj;
    CPUClusterState clusters[2];
    RISCVHartArrayState harts[2];
    MemoryRegion rom;
    MemoryRegion lim;
    MemoryRegion uncached;
    MemoryRegion pci_config;
    MemoryRegion pci_low;
    MemoryRegion pci_high;
};

/*
 * Model PCIe0 after the firmware has set up its outbound windows.
 * GPEX supplies ECAM and memory accesses, without the PLDA registers.
 */
static void vf2_create_pcie(VisionFive2State *s, DeviceState *plic)
{
    DeviceState *dev = qdev_new(TYPE_GPEX_HOST);
    SysBusDevice *bus = SYS_BUS_DEVICE(dev);
    MemoryRegion *mem = get_system_memory();
    MemoryRegion *mmio;

    qdev_prop_set_uint8(dev, "num-irqs", 1);
    qdev_prop_set_uint64(dev, PCI_HOST_ECAM_BASE, ecam.base);
    qdev_prop_set_uint64(dev, PCI_HOST_BELOW_4G_MMIO_BASE, mmio32.base);
    qdev_prop_set_uint64(dev, PCI_HOST_ABOVE_4G_MMIO_BASE, mmio64.base);
    qdev_prop_set_uint64(dev, PCI_HOST_ECAM_SIZE, ecam.size);
    qdev_prop_set_uint64(dev, PCI_HOST_BELOW_4G_MMIO_SIZE, mmio32.size);
    qdev_prop_set_uint64(dev, PCI_HOST_ABOVE_4G_MMIO_SIZE, mmio64.size);
    sysbus_realize_and_unref(bus, &error_fatal);

    memory_region_init_alias(&s->pci_config, OBJECT(s), "jh7110.ecam",
                             sysbus_mmio_get_region(bus, 0), 0, ecam.size);
    memory_region_add_subregion(mem, ecam.base, &s->pci_config);
    mmio = sysbus_mmio_get_region(bus, 1);
    memory_region_init_alias(&s->pci_low, OBJECT(s), "jh7110.mmio32",
                             mmio, mmio32.base, mmio32.size);
    memory_region_add_subregion(mem, mmio32.base, &s->pci_low);
    memory_region_init_alias(&s->pci_high, OBJECT(s), "jh7110.mmio64",
                             mmio, mmio64.base, mmio64.size);
    memory_region_add_subregion(mem, mmio64.base, &s->pci_high);
    sysbus_connect_irq(bus, 0, qdev_get_gpio_in(plic, VF2_PCIE_IRQ));
    gpex_set_irq_num(GPEX_HOST(dev), 0, VF2_PCIE_IRQ);
}

static void vf2_pcie_fdt(void *fdt, uint32_t plic)
{
    g_autofree char *name = g_strdup_printf("/soc/pci@%" HWADDR_PRIx,
                                            ecam.base);

    qemu_fdt_add_subnode(fdt, name);
    qemu_fdt_setprop_string(fdt, name, "compatible", "pci-host-ecam-generic");
    qemu_fdt_setprop_string(fdt, name, "device_type", "pci");
    qemu_fdt_setprop_cell(fdt, name, "#address-cells", 3);
    qemu_fdt_setprop_cell(fdt, name, "#size-cells", 2);
    qemu_fdt_setprop_cell(fdt, name, "#interrupt-cells", 1);
    qemu_fdt_setprop_cells(fdt, name, "bus-range", 0,
                           ecam.size / PCIE_MMCFG_SIZE_MIN - 1);
    qemu_fdt_setprop_sized_cells(fdt, name, "reg", 2, ecam.base, 2, ecam.size);
    qemu_fdt_setprop_sized_cells(fdt, name, "ranges",
        1, FDT_PCI_RANGE_MMIO, 2, mmio32.base, 2, mmio32.base, 2, mmio32.size,
        1, FDT_PCI_RANGE_MMIO_64BIT, 2, mmio64.base, 2, mmio64.base,
        2, mmio64.size);
    qemu_fdt_setprop(fdt, name, "dma-coherent", NULL, 0);
    /* All slots and INTx pins share the port's single PLIC input. */
    qemu_fdt_setprop_cells(fdt, name, "interrupt-map-mask", 0, 0, 0, 0);
    qemu_fdt_setprop_cells(fdt, name, "interrupt-map",
                           0, 0, 0, 0, plic, VF2_PCIE_IRQ);
}

/*
 * The display output, with the parts of the chip and the power management
 * chip that it depends on.
 */
static void vf2_create_display(DeviceState *plic)
{
    DeviceState *i2c, *display;
    I2CSlave *pmic;

    i2c = sysbus_create_simple(TYPE_DESIGNWARE_I2C, VF2_I2C5,
                               qdev_get_gpio_in(plic, VF2_I2C5_IRQ));
    pmic = i2c_slave_create_simple(DESIGNWARE_I2C(i2c)->bus, TYPE_AXP15060,
                                   VF2_PMIC_ADDR);

    display = qdev_new(TYPE_JH7110_DISPLAY);
    object_property_set_link(OBJECT(display), "pmic", OBJECT(pmic),
                             &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(display), &error_fatal);
    for (int i = 0; i < JH7110_DISPLAY_NUM_REGIONS; i++) {
        sysbus_mmio_map(SYS_BUS_DEVICE(display), i, display_regions[i]);
    }
}

/*
 * The nodes tell firmware that the display is there. An operating system
 * would also need the clock and reset controllers, so they are disabled.
 */
static void vf2_display_fdt(void *fdt)
{
    static const struct {
        const char *name;
        const char *compatible;
        unsigned int region;
        uint64_t size;
    } nodes[] = {
        { "hdmi", "starfive,jh7110-inno-hdmi", JH7110_DISPLAY_HDMI, 0x4000 },
        { "display", "starfive,jh7110-dc8200", JH7110_DISPLAY_DC8200, 0x2900 },
        { "power-controller", "starfive,jh7110-pmu", JH7110_DISPLAY_PMU,
          0x10000 },
    };

    for (int i = 0; i < ARRAY_SIZE(nodes); i++) {
        hwaddr base = display_regions[nodes[i].region];
        g_autofree char *name = g_strdup_printf("/soc/%s@%" HWADDR_PRIx,
                                                nodes[i].name, base);

        qemu_fdt_add_subnode(fdt, name);
        qemu_fdt_setprop_string(fdt, name, "compatible", nodes[i].compatible);
        qemu_fdt_setprop_sized_cells(fdt, name, "reg", 2, base,
                                     2, nodes[i].size);
        qemu_fdt_setprop_string(fdt, name, "status", "disabled");
    }
}

static void vf2_create_harts(VisionFive2State *s, unsigned int cluster,
                             const char *type, int first, int count)
{
    CPUClusterState *c = &s->clusters[cluster];
    RISCVHartArrayState *h = &s->harts[cluster];

    object_initialize_child(OBJECT(s), "cluster[*]", c, TYPE_CPU_CLUSTER);
    qdev_prop_set_uint32(DEVICE(c), "cluster-id", cluster);
    object_initialize_child(OBJECT(c), "cpus", h, TYPE_RISCV_HART_ARRAY);
    qdev_prop_set_string(DEVICE(h), "cpu-type", type);
    qdev_prop_set_uint32(DEVICE(h), "hartid-base", first);
    qdev_prop_set_uint32(DEVICE(h), "num-harts", count);
    qdev_prop_set_uint64(DEVICE(h), "resetvec", VF2_ROM);
    sysbus_realize(SYS_BUS_DEVICE(h), &error_fatal);
    qdev_realize(DEVICE(c), NULL, &error_fatal);
}

static void vf2_create_fdt(MachineState *ms)
{
    static const char compat[] = "starfive,visionfive-2-v1.3b\0starfive,jh7110";
    uint32_t intc[VF2_HARTS], contexts[2 * (2 * VF2_HARTS - 1)];
    uint32_t phandle = 1;
    uint32_t plic = phandle++;
    int len = 0, size;
    g_autofree char *uart = riscv_fdt_get_uart_nodename(uart0.base);
    char cluster[] = "/cpus/cpu-map/cluster0";
    void *fdt;

    if (ms->dtb) {
        ms->fdt = load_device_tree(ms->dtb, &size);
        if (!ms->fdt) {
            error_report("Cannot load device tree '%s'", ms->dtb);
            exit(1);
        }
        return;
    }

    fdt = riscv_create_board_device_tree("StarFive VisionFive 2 v1.3B",
                                         compat, &size);
    ms->fdt = fdt;
    qemu_fdt_setprop(fdt, "/", "compatible", compat, sizeof(compat));
    riscv_create_fdt_socket_memory(fdt, VF2_DRAM, ms->ram_size, 0, false);
    riscv_fdt_create_cpu_socket_subnode(fdt, VF2_TIMEBASE);
    qemu_fdt_add_subnode(fdt, cluster);
    for (int i = VF2_HARTS - 1; i >= 0; i--) {
        g_autofree char *name = g_strdup_printf("/cpus/cpu@%d", i);
        const char *cpu_compat[] = {
            i ? "sifive,u74-mc" : "sifive,s7", "riscv"
        };

        qemu_fdt_add_subnode(fdt, name);
        riscv_isa_write_fdt(RISCV_CPU(qemu_get_cpu(i)), fdt, name);
        riscv_create_fdt_socket_cpu_sifive(fdt, cluster, i, 0, 0,
                                           &phandle, intc);
        qemu_fdt_setprop_string_array(fdt, name, "compatible",
                                      (char **)cpu_compat,
                                      ARRAY_SIZE(cpu_compat));
        if (i) {
            qemu_fdt_setprop_string(fdt, name, "mmu-type", "riscv,sv39");
        } else {
            /* The monitor participates in reset but cannot run S-mode. */
            qemu_fdt_setprop_string(fdt, name, "status", "disabled");
        }
    }

    riscv_create_fdt_socket_clint(fdt, VF2_CLINT, 64 * KiB, 0, intc,
                                  VF2_HARTS, false);
    for (int i = 0; i < VF2_HARTS; i++) {
        contexts[len++] = cpu_to_be32(intc[i]);
        contexts[len++] = cpu_to_be32(IRQ_M_EXT);
        if (i) {
            contexts[len++] = cpu_to_be32(intc[i]);
            contexts[len++] = cpu_to_be32(IRQ_S_EXT);
        }
    }
    riscv_create_fdt_plic(fdt, VF2_PLIC, 64 * MiB, plic, 1, 0,
                          contexts, sizeof(contexts), VF2_PLIC_NDEV, false, 0);
    vf2_pcie_fdt(fdt, plic);
    vf2_display_fdt(fdt);
    riscv_create_fdt_uart(fdt, &uart0, VF2_UART_IRQ, AIA_TYPE_NONE, plic);
    qemu_fdt_setprop_cell(fdt, uart, "clock-frequency", VF2_UART_CLK);
    qemu_fdt_setprop_cell(fdt, uart, "reg-shift", 2);
    qemu_fdt_setprop_cell(fdt, uart, "reg-io-width", 4);
    qemu_fdt_add_subnode(fdt, "/aliases");
    qemu_fdt_setprop_string(fdt, "/aliases", "serial0", uart);
    qemu_fdt_add_subnode(fdt, "/chosen");
    qemu_fdt_setprop_string(fdt, "/chosen", "stdout-path", uart);
    qemu_fdt_setprop_cell(fdt, "/chosen", "starfive,boot-hart-id", 1);
    riscv_create_fdt_syscon(fdt, &phandle, VF2_TEST, 4 * KiB,
                            FINISHER_RESET, FINISHER_PASS, true);
}

static void vf2_boot(MachineState *ms)
{
    VisionFive2State *s = VISIONFIVE2_MACHINE(ms);
    RISCVHartArrayState *cpus = &s->harts[1];
    RISCVBootInfo info;
    hwaddr start = VF2_DRAM, end, dtb, entry = 0;

    vf2_create_fdt(ms);
    riscv_boot_info_init(&info, cpus);
    end = riscv_find_and_load_firmware(ms, &info,
                                       riscv_default_firmware_name(cpus),
                                       &start, NULL);
    if (ms->kernel_filename) {
        riscv_load_kernel(ms, &info, riscv_calc_kernel_start_addr(&info, end),
                          true, NULL);
        entry = info.image_low_addr;
    }
    dtb = riscv_compute_fdt_addr(VF2_DRAM, ms->ram_size, ms, &info);
    riscv_load_fdt(dtb, ms->fdt);
    riscv_setup_rom_reset_vec(ms, cpus, start, VF2_ROM, 32 * KiB, entry, dtb);
}

static void vf2_init(MachineState *ms)
{
    VisionFive2State *s = VISIONFIVE2_MACHINE(ms);
    MemoryRegion *mem = get_system_memory();
    g_autofree char *config = NULL;
    DeviceState *plic;

    if (ms->ram_size != 2 * GiB && ms->ram_size != 4 * GiB &&
        ms->ram_size != 8 * GiB) {
        error_report("VisionFive 2 requires -m 2G, 4G or 8G");
        exit(1);
    }
    vf2_create_harts(s, 0, TYPE_RISCV_CPU_SIFIVE_S7, 0, 1);
    vf2_create_harts(s, 1, ms->cpu_type, 1, VF2_HARTS - 1);

    memory_region_init_rom(&s->rom, NULL, "jh7110.rom", 32 * KiB,
                           &error_fatal);
    memory_region_add_subregion(mem, VF2_ROM, &s->rom);
    memory_region_init_ram(&s->lim, NULL, "jh7110.lim", 2 * MiB, &error_fatal);
    memory_region_add_subregion(mem, VF2_LIM, &s->lim);
    memory_region_add_subregion(mem, VF2_DRAM, ms->ram);
    memory_region_init_alias(&s->uncached, OBJECT(ms), "jh7110.uncached",
                             ms->ram, 0, ms->ram_size);
    memory_region_add_subregion(mem, VF2_DRAM_ALIAS, &s->uncached);

    riscv_aclint_swi_create(mem, VF2_CLINT, 0, VF2_HARTS, false);
    riscv_aclint_mtimer_create(mem, VF2_CLINT + RISCV_ACLINT_SWI_SIZE,
                               RISCV_ACLINT_DEFAULT_MTIMER_SIZE, 0, VF2_HARTS,
                               RISCV_ACLINT_DEFAULT_MTIMECMP,
                               RISCV_ACLINT_DEFAULT_MTIME, VF2_TIMEBASE, false);
    config = riscv_plic_hart_config_string(VF2_HARTS);
    plic = sifive_plic_create(mem, VF2_PLIC, config, VF2_HARTS, 0,
                              VF2_PLIC_NDEV + 1, 7, 0, 0x1000, 0x2000,
                              0x80, 0x200000, 0x1000, 64 * MiB);
    serial_mm_init(mem, uart0.base, 2, qdev_get_gpio_in(plic, VF2_UART_IRQ),
                   VF2_UART_CLK / 16, serial_hd(0), DEVICE_LITTLE_ENDIAN);
    sifive_test_create(VF2_TEST);
    /* Firmware flushes lines of the L2 cache, which is not simulated. */
    create_unimplemented_device("jh7110.ccache", VF2_CCACHE, 16 * KiB);
    vf2_create_pcie(s, plic);
    vf2_create_display(plic);
    vf2_boot(ms);
}

static void vf2_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char *const valid_cpu_types[] = {
        TYPE_RISCV_CPU_SIFIVE_U74, NULL
    };

    mc->desc = "StarFive VisionFive 2 (JH7110, initialized DRAM)";
    mc->init = vf2_init;
    mc->default_cpu_type = TYPE_RISCV_CPU_SIFIVE_U74;
    mc->valid_cpu_types = valid_cpu_types;
    mc->min_cpus = mc->default_cpus = mc->max_cpus = VF2_HARTS;
    mc->default_ram_id = "jh7110.dram";
    mc->default_ram_size = 8 * GiB;
}

static const TypeInfo vf2_types[] = {
    {
        .name = TYPE_VISIONFIVE2_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(VisionFive2State),
        .class_init = vf2_class_init,
    },
};

DEFINE_TYPES(vf2_types)
