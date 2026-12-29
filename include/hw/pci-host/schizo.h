/*
 * One PCI bus module of a schizo (UltraSPARC III) or tomatillo (UltraSPARC
 * IIIi) host bridge
 *
 * Copyright (c) 2026 Stefan Reinauer
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_PCI_HOST_SCHIZO_H
#define HW_PCI_HOST_SCHIZO_H

#include "hw/pci/pci_host.h"
#include "target/sparc/cpu-qom.h"
#include "hw/sparc/sun4u_iommu.h"
#include "qom/object.h"

#define SCHIZO_PBM_REGS     0x18000
#define SCHIZO_NR_INO       0x40

#define TYPE_SCHIZO_PBM "schizo-pbm"
OBJECT_DECLARE_SIMPLE_TYPE(SchizoPBMState, SCHIZO_PBM)

struct SchizoPBMState {
    PCIHostState parent_obj;

    /* properties */
    bool tomatillo;
    bool second;            /* bus A of schizo, port 1f of tomatillo */
    IOMMUState *iommu;

    SPARCCPU *cpu;
    MemoryRegion regs_mr;
    MemoryRegion controller_mr;
    MemoryRegion sync_mr;
    MemoryRegion config_mr;
    MemoryRegion mmio;
    MemoryRegion ioport;

    uint64_t regs[SCHIZO_PBM_REGS / 8];
    uint64_t irq_in;
    int irq_request;        /* the INO that the CPU works on, or -1 */
};

#endif
