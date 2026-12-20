#ifndef QEMU_UAE_PPC_OPTS_H
#define QEMU_UAE_PPC_OPTS_H

/* PPC model options parsed by ppc_cpu_init() (uae/qemu-uae-cpu.c). */

/*
 * "cacheop_nofault": skip the dummy-load translation probe in dcbf/dcbst/icbi
 * on the 32-bit hash MMU (target/ppc/translate.c, trans_DCBF/DCBST/ICBI).
 * Enabled by default for MorphOS CyberStorm PPC compatibility; disable with
 * model option "no_cacheop_nofault" / "cacheop_nofault=0" or env
 * QEMU_PPC_CACHEOP_NOFAULT=0.
 */
bool qemu_uae_ppc_cacheop_nofault(void);

#endif /* QEMU_UAE_PPC_OPTS_H */
