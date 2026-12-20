/*
 * PowerPC CPU library code for use with UAE
 * Copyright 2014 Frode Solheim <frode@fs-uae.net>
 * Adapted for QEMU 11.0 by Stefan Reinauer
 *
 * This library is free software; you can redistribute it and/or modify it
 * under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or (at
 * your option) any later version.
 *
 * This library is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
 * or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser General Public
 * License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/atomic.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/ppc/ppc.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "system/system.h"
#include "system/cpus.h"
#include "system/runstate.h"
#include "system/cpu-timers.h"
#include "system/memory.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "exec/tb-flush.h"
#include "exec/target_page.h"
#include "exec/translation-block.h"
#include "exec/memop.h"
#include "system/physmem.h"
#include "qemu/bswap.h"
#include "cpu.h"
#include "helper_regs.h"
#include "qemu-uae.h"
#include "qemu-uae-ppc-opts.h"

#include "uae/log.h"
#include "uae/ppc.h"
#include "uae/qemu.h"

#define BUSFREQ 66000000UL
#define TBFREQ 16600000UL
#define MAX_MEMORY_REGIONS 128

static struct {
    CPUPPCState *env;
    PowerPCCPU *cpu;
    int cpu_state;
    QemuThread pause_thread;
    uint32_t hid1;
} state;

/*
 * Set by UAE from the m68k thread when OS3.x/WarpOS has patched PPC code or
 * page tables directly in shared RAM. It is consumed by the PPC vCPU thread at
 * a cpu_exec() safe point before looking up the next TB.
 */
int uae_ppc_flush_requested;

static uint64_t indirect_read(void *opaque, hwaddr addr, unsigned size)
{
    addr += (uintptr_t) opaque;
    if (size == 8) {
        uint64_t retval = 0;
        uae_ppc_io_mem_read64(addr, &retval);
        return retval;
    } else {
        uint32_t retval = 0;
        uae_ppc_io_mem_read(addr, &retval, size);
        return retval;
    }
}

static void indirect_write(void *opaque, hwaddr addr, uint64_t data,
                           unsigned size)
{
    addr += (uintptr_t) opaque;
    if (size == 8) {
        uae_ppc_io_mem_write64(addr, data);
    } else {
        uae_ppc_io_mem_write(addr, data, size);
    }
}

static const MemoryRegionOps indirect_ops = {
    .read = indirect_read,
    .write = indirect_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
};

/** Deprecated, use qemu_uae_version instead */
void PPCAPI ppc_cpu_version(int *major, int *minor, int *revision)
{
    return qemu_uae_version(major, minor, revision);
}

static void qemu_uae_machine_reset(void *opaque)
{
    PowerPCCPU *cpu = opaque;
    cpu_reset(CPU(cpu));
    cpu_ppc_tb_reset(&cpu->env);
}

static bool qemu_uae_machine_init(const char *model)
{
    ObjectClass *oc;
    Object *cpuobj;
    Error *err = NULL;

    uae_log("QEMU: Initializing PPC CPU model %s\n", model);

    /* Find the CPU class */
    oc = cpu_class_by_name(TYPE_POWERPC_CPU, model);
    if (!oc) {
        uae_log("QEMU: Unknown CPU model %s\n", model);
        return false;
    }

    /* Create CPU object */
    cpuobj = object_new(object_class_get_name(oc));
    state.cpu = POWERPC_CPU(cpuobj);
    state.env = &state.cpu->env;

    /* Realize the CPU */
    qdev_realize(DEVICE(cpuobj), NULL, &err);
    if (err) {
        uae_log("QEMU: Failed to realize CPU: %s\n", error_get_pretty(err));
        error_free(err);
        object_unref(cpuobj);
        state.cpu = NULL;
        state.env = NULL;
        return false;
    }

    cpu_ppc_tb_init(state.env, TBFREQ);
    qemu_register_reset(qemu_uae_machine_reset, state.cpu);
    return true;
}

static bool initialize(const char *model)
{
    static bool initialized = false;
    if (initialized) {
        return false;
    }

    qemu_uae_mutex_lock();

    /* Create CPU */
    if (!qemu_uae_machine_init(model)) {
        qemu_uae_mutex_unlock();
        return false;
    }

    /* Doesn't really do anything except in KVM mode */
    cpu_synchronize_all_post_init();

    /* Exception vector base at 0xfff00000, instead of 0x00000000 */
    hreg_store_msr(state.env, 1 << MSR_EP, 0);

    /* Log CPU model identifier */
    uae_log("QEMU: CPU PVR 0x%08x\n", state.env->spr[SPR_PVR]);

    initialized = true;
    qemu_uae_mutex_unlock();
    return true;
}

typedef void (*uae_ppc_option_cb)(const char *opt, size_t len, void *opaque);

static bool parse_model_string(const char *model_opts, char *model_out,
                               size_t model_out_size,
                               uae_ppc_option_cb on_option, void *opaque)
{
    const char *p;
    size_t len;

    if (!model_opts || !model_opts[0]) {
        uae_log("QEMU: Empty PPC CPU model string\n");
        return false;
    }

    /*
     * Accept "<model>" or "<model>;opt1;opt2" (also '+' as separator for
     * compatibility with "<model>+opt"). Leading/trailing spaces around
     * tokens are trimmed; unknown options are logged and skipped so future
     * configs remain compatible with older plugins.
     */
    p = model_opts;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    len = strcspn(p, ";+");
    const char *sep = p + len;
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) {
        len--;
    }
    if (len == 0) {
        uae_log("QEMU: Empty PPC CPU model in '%s'\n", model_opts);
        return false;
    }
    if (len >= model_out_size) {
        uae_log("QEMU: PPC model name too long: %s\n", model_opts);
        return false;
    }
    memcpy(model_out, p, len);
    model_out[len] = '\0';

    while (*sep) {
        const char *opt = sep + 1;
        while (*opt == ' ' || *opt == '\t') {
            opt++;
        }
        size_t opt_len = strcspn(opt, ";+");
        sep = opt + opt_len;
        while (opt_len > 0 &&
               (opt[opt_len - 1] == ' ' || opt[opt_len - 1] == '\t')) {
            opt_len--;
        }
        if (opt_len > 0 && on_option) {
            on_option(opt, opt_len, opaque);
        }
    }
    return true;
}

/*
 * "cacheop_nofault" option: skip the dummy-load translation probe in
 * dcbf, dcbst and icbi on the 32-bit hash MMU (POWERPC_MMU_32B). Enabled by
 * default so MorphOS boots on CyberStorm PPC without config changes; can be
 * disabled via model option "no_cacheop_nofault" / "cacheop_nofault=0" or
 * QEMU_PPC_CACHEOP_NOFAULT=0. See trans_DCBF() in target/ppc/translate.c.
 */
static bool uae_cacheop_nofault = true;

bool qemu_uae_ppc_cacheop_nofault(void)
{
    return uae_cacheop_nofault;
}

typedef struct UAEPPCOptions {
    bool cacheop_nofault;
} UAEPPCOptions;

static void parse_ppc_option(const char *opt, size_t len, void *opaque)
{
    UAEPPCOptions *opts = opaque;

    if ((len == strlen("cacheop_nofault") &&
         strncasecmp(opt, "cacheop_nofault", len) == 0) ||
        (len == strlen("cacheop_nofault=1") &&
         strncasecmp(opt, "cacheop_nofault=1", len) == 0)) {
        opts->cacheop_nofault = true;
    } else if ((len == strlen("no_cacheop_nofault") &&
                strncasecmp(opt, "no_cacheop_nofault", len) == 0) ||
               (len == strlen("cacheop_nofault=0") &&
                strncasecmp(opt, "cacheop_nofault=0", len) == 0)) {
        opts->cacheop_nofault = false;
    } else {
        uae_log("QEMU: ignoring unknown PPC model option '%.*s'\n",
                (int)len, opt);
    }
}

bool PPCAPI ppc_cpu_init(const char* model_opts, uint32_t hid1)
{
    char model[64];
    UAEPPCOptions opts;
    const char *env_cacheop;

    /* In case qemu_uae_init hasn't been called by the user yet */
    qemu_uae_init();

    opts.cacheop_nofault = true;
    env_cacheop = getenv("QEMU_PPC_CACHEOP_NOFAULT");
    if (env_cacheop && env_cacheop[0]) {
        opts.cacheop_nofault = (strcmp(env_cacheop, "0") != 0);
    }

    if (!parse_model_string(model_opts, model, sizeof(model),
                            parse_ppc_option, &opts)) {
        return false;
    }

    const char *qemu_model = model;
    if (strcasecmp(model, "603ev") == 0) {
        qemu_model = "603e7v1";
    } else if (strcasecmp(model, "604e") == 0) {
        qemu_model = "604e_v2.4";
    }
    uae_log("QEMU: ppc_cpu_init_with_model %s => %s\n", model, qemu_model);
    state.hid1 = hid1;
    if (!initialize(qemu_model)) {
        return false;
    }

    /* Only a successful first initialisation updates runtime options. */
    uae_cacheop_nofault = opts.cacheop_nofault;
    if (uae_cacheop_nofault) {
        uae_log("QEMU: PPC dcbf/dcbst/icbi without translation probe "
                "(cacheop_nofault, 32-bit hash MMU only)\n");
    } else {
        uae_log("QEMU: PPC dcbf/dcbst/icbi translation probe enabled "
                "(cacheop_nofault=0)\n");
    }
    return true;
}

bool PPCAPI qemu_uae_ppc_init(const char* model, uint32_t hid1)
{
    return ppc_cpu_init(model, hid1);
}

bool PPCAPI qemu_uae_ppc_in_cpu_thread(void)
{
    if (!state.cpu) {
        return false;
    }
    return qemu_cpu_is_self(CPU(state.cpu));
}

static void qemu_uae_lock_if_needed(void)
{
    if (qemu_uae_ppc_in_cpu_thread() == false) {
        qemu_uae_mutex_lock();
    }
}

static void qemu_uae_unlock_if_needed(void)
{
    if (qemu_uae_ppc_in_cpu_thread() == false) {
        qemu_uae_mutex_unlock();
    }
}

typedef struct UAEMemoryRegion {
    Object parent_obj;
    MemoryRegion mr;
    uint8_t *host;                 /* uae_hostmem_ops only: host bytes, */
    hwaddr base;                   /* guest address */
    uint64_t size;                 /* and length of the region */
} UAEMemoryRegion;

#define TYPE_UAE_MEMORY_REGION "uae-memory-region"

static void uae_memory_region_register_types(void)
{
    static const TypeInfo info = {
        .name = TYPE_UAE_MEMORY_REGION,
        .parent = TYPE_OBJECT,
        .instance_size = sizeof(UAEMemoryRegion),
    };

    type_register_static(&info);
}

type_init(uae_memory_region_register_types)

/*
 * UAE can map the same host memory at more than one guest address. In the
 * tested CyberStorm PPC configuration (128 MB board RAM at 0x08000000) the
 * 512 KB boot area at 0xfff00000 shares its host bytes with guest 0x0ff80000.
 * Two ram_ptr regions over one host buffer are two RAMBlocks. TCG files a
 * translation under the RAMBlock its host lookup returns, but a store
 * invalidates code only through the RAMBlock it went through, so code written
 * through one alias can keep running stale translations.
 *
 * For accepted mappings, host memory (UAE allocates it) is therefore covered
 * by backing RAM regions, mapped only via aliases, whose host ranges never
 * overlap. An accepted host-backed guest region is built from aliases into
 * them: the parts of its host range that existing backings cover alias those
 * backings, each uncovered gap gets a new backing. QEMU rounds a RAMBlock's
 * length up to a multiple of the larger of the host and target page size, so
 * a new backing must be a multiple of that long; then each byte
 * covered by a backing belongs to one retained backing, whatever the mapping
 * order. Backings are never released. A full remap first prepares the
 * backings of usable plans, largest host ranges first, to reduce splitting,
 * and then maps the regions in the caller's order, creating any further
 * backing a region still needs.
 *
 * TCG needs a whole guest page at a page-aligned offset in its RAMBlock, so
 * a piece is used only when its guest address and its offset in the backing
 * are equal modulo the target page size. Splitting can add dispatch sections
 * (section indices are 16 bits wide), so a plan of more than one piece is
 * refused when the pieces of all mapped regions (an unsplit region counts
 * once) would exceed UAE_MAX_PIECES, a budget well below that limit. A plan
 * that needs a new backing whose length is not a page multiple is refused
 * too. A refused region is not mapped through a RAMBlock (that could give
 * overlapping host bytes a second RAM address): it is mapped as I/O on its
 * host bytes (uae_hostmem_ops below), and the log says so. A full remap
 * removes all regions, checks each plan (piece budget included, with no
 * region mapped) and creates the backings of the usable ones. It then maps
 * the regions, planning and checking each again over the backings present
 * then (the budget counts the regions mapped before) and creating the
 * backings that plan still needs: a region refused in the first pass can be
 * mapped, and one refused now can leave a backing for its gaps. A backing is
 * mapped only through the regions that use it.
 *
 * The backing table and the piece lists grow on demand: host memory is never
 * mapped as indirect I/O: stores that indirect_write() forwards to UAE bypass
 * QEMU's RAM code invalidation. Only a NULL host or size 0 selects that path.
 */
typedef struct UAEbacking {
    UAEMemoryRegion *owner;
    uintptr_t host;
    uint64_t size;
} UAEbacking;

struct UAEregion
{
    struct MemoryRegion *region;   /* mapped MR: alias, container or I/O */
    hwaddr addr;
    unsigned int size;
    void *host;                    /* from UAE; NULL or size 0: indirect I/O */
    int npieces;                   /* > 0: region is a container of pieces */
    UAEMemoryRegion **pieces;      /* g_new'd, npieces entries */
    char name[64];
};

static struct UAEregion added_regions[MAX_MEMORY_REGIONS + 1];
static UAEbacking *backings;       /* g_renew'd, never shrinks */
static int nbackings, backings_cap;

/* Backing index covering host address h, or -1. */
static int uae_backing_at(uintptr_t h)
{
    for (int b = 0; b < nbackings; b++) {
        if (h >= backings[b].host &&
            (uint64_t)(h - backings[b].host) < backings[b].size) {
            return b;
        }
    }
    return -1;
}

/* Lowest backing start in (h, end), or end when none starts there. */
static uintptr_t uae_next_backing_start(uintptr_t h, uintptr_t end)
{
    uintptr_t next = end;
    for (int b = 0; b < nbackings; b++) {
        if (backings[b].host > h && backings[b].host < next) {
            next = backings[b].host;
        }
    }
    return next;
}

static int uae_backing_new(uintptr_t h, uint64_t size, const char *name)
{
    int b = nbackings;
    if (b == backings_cap) {
        backings_cap = backings_cap ? backings_cap * 2 : 16;
        backings = g_renew(UAEbacking, backings, backings_cap);
    }
    backings[b].owner = (UAEMemoryRegion *)object_new(TYPE_UAE_MEMORY_REGION);
    memory_region_init_ram_ptr(&backings[b].owner->mr, OBJECT(backings[b].owner),
                               name, size, (void *)h);
    backings[b].host = h;
    backings[b].size = size;
    nbackings++;
    uae_log("QEMU: backing %02d %p [+%8x] '%s'\n", b, (void *)h,
            (uint32_t)size, name);
    return b;
}

/*
 * Host bytes [h, h + len) were stored to through a uae_hostmem_ops region.
 * Do for each backing that covers some of them what a RAM store does
 * (invalidate_and_set_dirty() in system/physmem.c): invalidate the code
 * translated from them and mark them dirty. Called with the BQL held.
 */
static void uae_host_stored(uintptr_t h, uint64_t len)
{
    uintptr_t end = h + len;

    while (h < end) {
        int b = uae_backing_at(h);
        uintptr_t next = b < 0 ? uae_next_backing_start(h, end)
                               : MIN(end, backings[b].host +
                                          (uintptr_t)backings[b].size);
        if (b >= 0) {
            MemoryRegion *mr = &backings[b].owner->mr;
            ram_addr_t ra = memory_region_get_ram_addr(mr) +
                            (h - backings[b].host);
            uint8_t mask = memory_region_get_dirty_log_mask(mr);

            if (mask) {
                mask = physical_memory_range_includes_clean(ra, next - h, mask);
            }
            if (mask & (1 << DIRTY_MEMORY_CODE)) {
                tb_invalidate_phys_range(NULL, ra, ra + (next - h) - 1);
                mask &= ~(1 << DIRTY_MEMORY_CODE);
            }
            physical_memory_set_dirty_range(ra, next - h, mask);
        }
        h = next;
    }
}

/*
 * I/O on the host bytes of a region the planner refused (opaque: its
 * UAEMemoryRegion). TCG translates code fetched from I/O as a one-insn TB
 * that is not entered in the physical TB hash (tb_gen_code()); stores
 * invalidate the code translated through the backings, see
 * uae_host_stored(). Subpage dispatch does not clip an I/O access to the
 * visible part of the region (address_space_translate_internal() clips only
 * RAM), so an access can run past the region's end or into a region mapped
 * over it. Only the leading bytes that the system address space resolves to
 * this region are served here (none if the first byte no longer resolves to
 * this region); the rest goes through the address space. If
 * uae_hostmem_own() refuses the rest, nothing of the transfer is served
 * here; an error the address space returns for the rest after that check
 * does not undo the bytes served here. uae_hostmem_accepts() checks the
 * bytes from this region to the end of the transfer it is passed in the
 * current map, refused regions like clipped RAM, so subpage_accepts()
 * refuses a transfer that reaches unassigned space through refused regions
 * or RAM before any byte of it is stored, also when it starts in an earlier
 * region of the page. TCG can split an unaligned access into several
 * transfers, each checked and completed on its own: a refused transfer
 * does not undo the earlier ones and, on the 32-bit PPC models, does not
 * stop the later ones either (a refused load transfer reads as 0). A
 * subpage built for an earlier map walks that map: RAM and other I/O that
 * it reaches directly are checked and served there (accepted regions are
 * RAM as before), but this callback checks its whole transfer in the
 * current map and forwards the rest there, also RAM, so one access can use
 * both maps. Other I/O is checked one transaction at a time, sized by its
 * guest address (execution sizes it by the region offset, as before); a
 * hole inside a checked transaction is not seen. QEMU sizes the transfer
 * passed here from the bytes left, not clipped to the region as RAM is.
 * More generally, QEMU treats this region as I/O, not as RAM, in all its
 * memory paths (TLB and subpage dispatch, buffer walks, fixed-width
 * physical accesses), so an access, also one inside the region, can be
 * split, checked, refused and partly completed differently than when the
 * region was RAM: other I/O can receive other bytes and sizes, other host
 * bytes can be written, and the whole access can pass where it failed with
 * RAM or the other way round. The callbacks below copy the host bytes with
 * memcpy(), which gives no single-copy atomicity guarantee, and resolve
 * every transfer, also one that a map change overtook after dispatch, in
 * the map in effect when they run; a RAM access can differ in both. This
 * code does not try to reproduce the RAM behaviour there.
 */
static const MemoryRegionOps uae_hostmem_ops;

/* Leading bytes of [addr, addr + size) of region o, at guest address
 * o->base + addr, that the system address space resolves to o itself. */
static unsigned uae_hostmem_run(UAEMemoryRegion *o, hwaddr addr,
                                unsigned size, bool is_write,
                                MemTxAttrs attrs)
{
    unsigned n = 0;

    while (n < size && addr + n < o->size) {
        hwaddr xlat, l = 1;
        MemoryRegion *mr = address_space_translate(&address_space_memory,
                                                   o->base + addr + n, &xlat,
                                                   &l, is_write, attrs);
        if (mr != &o->mr || xlat != addr + n) {
            break;
        }
        n++;
    }
    return n;
}

/* Whether the current map accepts len bytes at guest address a, walked as
 * flatview_access_valid() walks a transfer, except that the visible bytes
 * of refused regions are skipped like clipped RAM; other I/O is checked
 * one transaction at a time, sized from what is left of len. */
static bool uae_hostmem_valid(hwaddr a, uint64_t len, bool is_write,
                              MemTxAttrs attrs)
{
    while (len) {
        hwaddr xlat, l = len;
        MemoryRegion *mr = address_space_translate(&address_space_memory, a,
                                                   &xlat, &l, is_write,
                                                   attrs);
        if (mr->ops == &uae_hostmem_ops) {
            l = uae_hostmem_run(mr->opaque, xlat, len, is_write, attrs);
            if (!l) {
                return false;
            }
        } else if (!memory_access_is_direct(mr, is_write, attrs)) {
            l = memory_access_size(mr, l, a);
            if (!memory_region_access_valid(mr, xlat, l, is_write, attrs)) {
                return false;
            }
        }
        len -= l;
        a += l;
    }
    return true;
}

/* Bytes of the transfer at addr (as passed to the callback) that region o
 * serves itself, or -1 if that transfer is refused. The callback does not
 * know the map that dispatched the access: if addr no longer resolves to o
 * (the map changed after the access was dispatched), o serves none of it
 * and the whole transfer is resolved against the map in effect when the
 * callback runs. */
static int uae_hostmem_own(UAEMemoryRegion *o, hwaddr addr, unsigned size,
                           bool is_write, MemTxAttrs attrs)
{
    unsigned n;

    RCU_READ_LOCK_GUARD();
    n = uae_hostmem_run(o, addr, size, is_write, attrs);
    if (n < size && !uae_hostmem_valid(o->base + addr + n, size - n,
                                       is_write, attrs)) {
        return -1;
    }
    return n;
}

static bool uae_hostmem_accepts(void *opaque, hwaddr addr, unsigned size,
                                bool is_write, MemTxAttrs attrs)
{
    return uae_hostmem_own(opaque, addr, size, is_write, attrs) >= 0;
}

static MemTxResult uae_hostmem_read(void *opaque, hwaddr addr,
                                    uint64_t *data, unsigned size,
                                    MemTxAttrs attrs)
{
    UAEMemoryRegion *o = opaque;
    uint8_t buf[8];
    int n = uae_hostmem_own(o, addr, size, false, attrs);
    MemTxResult res = MEMTX_OK;

    if (n < 0) {
        *data = 0;
        return MEMTX_DECODE_ERROR;
    }
    memcpy(buf, o->host + addr, n);
    if (n < size) {
        res = address_space_read(&address_space_memory, o->base + addr + n,
                                 attrs, buf + n, size - n);
    }
    *data = ldn_be_p(buf, size);
    return res;
}

static MemTxResult uae_hostmem_write(void *opaque, hwaddr addr,
                                     uint64_t data, unsigned size,
                                     MemTxAttrs attrs)
{
    UAEMemoryRegion *o = opaque;
    uint8_t buf[8];
    int n = uae_hostmem_own(o, addr, size, true, attrs);

    if (n < 0) {
        return MEMTX_DECODE_ERROR;
    }
    stn_be_p(buf, size, data);
    if (n) {
        memcpy(o->host + addr, buf, n);
        uae_host_stored((uintptr_t)o->host + addr, n);
    }
    if (n < size) {
        return address_space_write(&address_space_memory, o->base + addr + n,
                                   attrs, buf + n, size - n);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps uae_hostmem_ops = {
    .read_with_attrs = uae_hostmem_read,
    .write_with_attrs = uae_hostmem_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
        .unaligned = true,
        .accepts = uae_hostmem_accepts,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 8,
        .unaligned = true,
    },
};

typedef struct UAEpiece {
    uint64_t off;     /* offset in the guest region */
    uint64_t size;
    int backing;      /* -1 in a dry plan: a new backing would start here */
    uint64_t boff;    /* offset in the backing */
} UAEpiece;

/* Budget for split plans (unsplit regions count once), well below the
 * 65536 sections a 16-bit section index allows */
#define UAE_MAX_PIECES 4096

/* Split host range [h, h + size) into pieces over existing backings, creating
 * backings for the uncovered gaps (a dry plan only describes them). Returns
 * the piece count; *out is g_new'd. */
static int uae_plan(uintptr_t h, uint64_t size, const char *name, bool dry,
                    UAEpiece **out)
{
    uintptr_t cur = h, end = h + size;
    int n = 0, cap = 4;
    UAEpiece *p = g_new(UAEpiece, cap);

    if (end < h) {
        uae_log("QEMU: host range %p [+%8x] wraps the address space\n",
                (void *)h, (uint32_t)size);
        abort();
    }
    while (cur < end) {
        int b = uae_backing_at(cur);
        uint64_t len;
        if (b < 0 && !dry) {
            b = uae_backing_new(cur, uae_next_backing_start(cur, end) - cur, name);
        }
        len = b < 0 ? (uint64_t)(uae_next_backing_start(cur, end) - cur)
                    : MIN((uint64_t)(end - cur),
                          backings[b].size - (uint64_t)(cur - backings[b].host));
        if (n == cap) {
            cap *= 2;
            p = g_renew(UAEpiece, p, cap);
        }
        p[n].off = cur - h;
        p[n].size = len;
        p[n].backing = b;
        p[n].boff = b < 0 ? 0 : cur - backings[b].host;
        n++;
        cur += len;
    }
    *out = p;
    return n;
}

/* NULL if the n pieces of a dry plan for a region at guest address start
 * can be mapped, else the reason why not. QEMU rounds a backing RAMBlock's
 * length up to a multiple of round + 1. */
static const char *uae_plan_unusable(hwaddr start, const UAEpiece *p, int n)
{
    uint64_t mask = qemu_target_page_size() - 1;
    uint64_t round = MAX(qemu_real_host_page_size(),
                         qemu_target_page_size()) - 1;
    int mapped = 0;

    for (int k = 0; k < n; k++) {
        if ((start + p[k].off - p[k].boff) & mask) {
            return "host and guest page offsets differ";
        }
        if (p[k].backing < 0 && (p[k].size & round)) {
            return "a new backing would not be a page multiple long";
        }
    }
    for (int i = 0; i < MAX_MEMORY_REGIONS; i++) {
        if (added_regions[i].region) {
            mapped += added_regions[i].npieces ? added_regions[i].npieces : 1;
        }
    }
    if (n > 1 && mapped + n > UAE_MAX_PIECES) {
        return "too many pieces";
    }
    return NULL;
}

static void uae_region_delete(struct UAEregion *mem)
{
    memory_region_del_subregion(get_system_memory(), mem->region);
    for (int i = 0; i < mem->npieces; i++) {
        memory_region_del_subregion(mem->region, &mem->pieces[i]->mr);
        object_unref(OBJECT(mem->pieces[i]));
    }
    g_free(mem->pieces);
    mem->pieces = NULL;
    mem->npieces = 0;
    object_unref(memory_region_owner(mem->region));
    mem->region = NULL;
}

static void ppc_cpu_map_add(PPCMemoryRegion *r)
{
    int i;
    for (i = 0; i < MAX_MEMORY_REGIONS; i++) {
        struct UAEregion *region = &added_regions[i];
        /* FlatViews keep the regions they resolve to until RCU readers end. */
        UAEMemoryRegion *owner;
        UAEpiece *p = NULL;
        const char *why = NULL;
        int n = 0;
        if (region->region != NULL)
            continue;
        uae_log("QEMU: %02d %08x [+%8x]  =>  %p  \"%s\")\n",
                i, r->start, r->size, r->memory, r->name);
        region->addr = r->start;
        region->size = r->size;
        region->host = r->memory;
        region->npieces = 0;
        region->pieces = NULL;
        snprintf(region->name, sizeof(region->name), "%s", r->name ? r->name : "");
        if (r->memory && r->size) {
            n = uae_plan((uintptr_t)r->memory, r->size, region->name, true, &p);
            why = uae_plan_unusable(r->start, p, n);
            g_free(p);
            p = NULL;
            n = 0;
            if (!why) {
                n = uae_plan((uintptr_t)r->memory, r->size, region->name,
                             false, &p);
            }
        }
        owner = (UAEMemoryRegion *)object_new(TYPE_UAE_MEMORY_REGION);
        if (why) {
            uae_log("QEMU: region %02d %08x: %s, mapped as I/O on its host"
                    " memory (slower)\n", i, r->start, why);
            owner->host = r->memory;
            owner->base = r->start;
            owner->size = r->size;
            memory_region_init_io(&owner->mr, OBJECT(owner), &uae_hostmem_ops,
                                  owner, region->name, r->size);
        } else if (n == 1) {
            memory_region_init_alias(&owner->mr, OBJECT(owner), region->name,
                                     &backings[p[0].backing].owner->mr, p[0].boff,
                                     r->size);
        } else if (n > 1) {
            uae_log("QEMU: region %02d %08x spans %d backings\n", i, r->start, n);
            memory_region_init(&owner->mr, OBJECT(owner), region->name, r->size);
            region->pieces = g_new(UAEMemoryRegion *, n);
            for (int k = 0; k < n; k++) {
                UAEMemoryRegion *po = (UAEMemoryRegion *)object_new(TYPE_UAE_MEMORY_REGION);
                memory_region_init_alias(&po->mr, OBJECT(po), region->name,
                                         &backings[p[k].backing].owner->mr, p[k].boff,
                                         p[k].size);
                memory_region_add_subregion(&owner->mr, p[k].off, &po->mr);
                region->pieces[k] = po;
            }
            region->npieces = n;
        } else {
            memory_region_init_io(&owner->mr, OBJECT(owner), &indirect_ops,
                                  (void *) (uintptr_t) r->start, region->name,
                                  r->size);
        }
        g_free(p);
        memory_region_add_subregion(get_system_memory(), r->start, &owner->mr);
        region->region = &owner->mr;
        return;
    }
    uae_log("QEMU: no free region slot for %08x [+%8x], not mapped\n",
            r->start, r->size);
}

/* Create the backings that a usable plan for r needs, without mapping r. */
static void uae_prepare_backings(PPCMemoryRegion *r)
{
    const char *name = r->name ? r->name : "";
    UAEpiece *p = NULL;
    int n = uae_plan((uintptr_t)r->memory, r->size, name, true, &p);
    bool usable = !uae_plan_unusable(r->start, p, n);

    g_free(p);
    if (usable) {
        uae_plan((uintptr_t)r->memory, r->size, name, false, &p);
        g_free(p);
    }
}

static void ppc_cpu_map_memory_single(PPCMemoryRegion *r)
{
    int i;
    uae_log("QEMU: Map single memory region %08x + %08x '%s' (%p):\n",
            r->start, r->size, r->name, r->memory);

    if (r->alias == 0xffffffff) {
        for (i = 0; i < MAX_MEMORY_REGIONS; i++) {
            struct UAEregion *mem = &added_regions[i];
            if (mem->region == NULL)
                continue;
            if (mem->addr >= r->start && mem->addr < r->start + r->size) {
                uae_log("QEMU: region %02d %08x %08x deleted\n", i,
                        (uint32_t)mem->addr,
                        mem->size);
                uae_region_delete(mem);
            }
        }
        return;
    }

    for (i = 0; i < MAX_MEMORY_REGIONS; i++) {
        struct UAEregion *mem = &added_regions[i];
        if (mem->region == NULL)
            continue;
        if (mem->addr == r->start && mem->size == r->size) {
            if (mem->host == r->memory) {
                /* Same host memory: keep the region. */
                return;
            }
            uae_log("QEMU: region %02d replaced\n", i);
            /*
             * Never re-initialise a live MemoryRegion in place. While each
             * host-backed region had a RAMBlock of its own, that leaked the
             * RAMBlock, and self-modifying code (e.g. a program loaded over
             * old code after a warm reboot) could keep running stale
             * translations.
             */
            uae_region_delete(mem);
            break;
        }
    }
    ppc_cpu_map_add(r);
}

static void ppc_cpu_map_memory_multi(PPCMemoryRegion *regions, int count)
{
    int i;
    bool done[MAX_MEMORY_REGIONS] = { false };

    uae_log("QEMU: Map memory regions:\n");
    if (count >= MAX_MEMORY_REGIONS) {
        uae_log("QEMU: Too many memory regions!\n");
        return;
    }

    /* Remove all existing memory regions */
    for (i = 0; i < MAX_MEMORY_REGIONS; i++) {
        struct UAEregion *mem = &added_regions[i];
        if (mem->region == NULL)
            continue;
        uae_region_delete(mem);
    }

    /* Prepare the backings of usable plans, largest host range first, so
     * that a contained range can alias its container's backing in one piece;
     * then map the regions in the caller's order, as before, creating any
     * further backing a region still needs. */
    for (;;) {
        int pick = -1;
        for (i = 0; i < count; i++) {
            if (!done[i] && regions[i].memory && regions[i].size &&
                (pick < 0 || regions[i].size > regions[pick].size)) {
                pick = i;
            }
        }
        if (pick < 0) {
            break;
        }
        done[pick] = true;
        uae_prepare_backings(&regions[pick]);
    }
    for (i = 0; i < count; i++) {
        ppc_cpu_map_add(&regions[i]);
    }
}

void PPCAPI ppc_cpu_map_memory(PPCMemoryRegion *regions, int count)
{
    qemu_uae_lock_if_needed();
    /* Batch the whole remap in one memory transaction. */
    memory_region_transaction_begin();
    if (count >= 0)
        ppc_cpu_map_memory_multi(regions, count);
    else
        ppc_cpu_map_memory_single(regions);
    memory_region_transaction_commit();
    qemu_uae_unlock_if_needed();
}

void PPCAPI qemu_uae_ppc_external_interrupt(bool enable)
{
    if (!state.cpu) {
        return;
    }
    ppc_set_irq(state.cpu, PPC_INTERRUPT_EXT, enable ? 1 : 0);
}

int PPCAPI qemu_uae_lock(int type)
{
    int result = 0;
    if (type == QEMU_UAE_LOCK_TRYLOCK) {
        result = qemu_uae_mutex_trylock();
    } else if (type == QEMU_UAE_LOCK_TRYLOCK_CANCEL) {
        qemu_uae_mutex_trylock_cancel();
    } else if (type == QEMU_UAE_LOCK_ACQUIRE) {
        qemu_uae_mutex_lock();
    } else if (type == QEMU_UAE_LOCK_RELEASE) {
        qemu_uae_mutex_unlock();
    }
    return result;
}

void PPCAPI ppc_cpu_run_continuous(void)
{
    uae_log("QEMU: Running main loop\n");
    qemu_uae_mutex_lock();

    cpu_enable_ticks();
    runstate_set(RUN_STATE_RUNNING);
    vm_state_notify(1, RUN_STATE_RUNNING);
    resume_all_vcpus();

    qemu_uae_set_started();

    /* The main loop iteration unlocks and relocks the iothread lock */
    main_loop();
}

void PPCAPI ppc_cpu_reset(void)
{
    if (!state.cpu) {
        uae_log("QEMU: Reset CPU ignored (CPU not initialized)\n");
        return;
    }
    uae_log("QEMU: Reset CPU\n");
    cpu_reset(CPU(state.cpu));
    state.env->spr[SPR_HID1] = state.hid1;
    uae_log("QEMU: NIP = 0x%08x\n", state.env->nip);

    uae_log("QEMU: Flushing all JIT translation blocks\n");
    queue_tb_flush(CPU(state.cpu));
}

void PPCAPI ppc_cpu_flush_jit(void)
{
    qatomic_set(&uae_ppc_flush_requested, 1);

    /*
     * Direct-chained TBs can keep running generated code without returning to
     * cpu_exec_loop(). Kick the PPC vCPU so the pending flush is consumed at
     * the next TB boundary.
     */
    if (state.cpu) {
        cpu_exit(CPU(state.cpu));
    }
}

static void qemu_uae_log_cpu_state(void)
{
    int flags = 0;
    if (!state.cpu) {
        return;
    }
    uae_log("QEMU: PPC CPU dump:\n");
    cpu_dump_state(CPU(state.cpu), stderr, flags);
}

static bool qemu_uae_all_vcpus_paused(void)
{
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        if (!cpu->stopped) {
            return false;
        }
    }
    return true;
}

/* pause_all_vcpus() issues the stop request once and then waits without a
 * timeout; a concurrent resume_all_vcpus() (a PPC-initiated reboot racing
 * a WinUAE pause or quit) clears the request and the wait never finishes.
 * This variant re-arms the request until every vCPU has really stopped.
 * Must be called with the BQL held, from outside the vCPU thread. */
static void qemu_uae_pause_all_vcpus(void)
{
    CPUState *cpu;
    int waited_ms = 0;

    qemu_clock_enable(QEMU_CLOCK_VIRTUAL, false);
    CPU_FOREACH(cpu) {
        cpu->stop = true;
        cpu_exit(cpu);
    }
    while (!qemu_uae_all_vcpus_paused()) {
        qemu_uae_mutex_unlock();
        g_usleep(2000);
        qemu_uae_mutex_lock();
        waited_ms += 2;
        CPU_FOREACH(cpu) {
            if (!cpu->stopped) {
                if (!cpu->stop) {
                    uae_log("QEMU: pause request was cancelled, re-arming\n");
                    cpu->stop = true;
                }
                cpu_exit(cpu);
            }
        }
        if (waited_ms % 1000 == 0) {
            uae_log("QEMU: still waiting for vCPU pause (%d ms)\n", waited_ms);
        }
    }
}

void PPCAPI ppc_cpu_set_state(int set_state)
{
    if (!state.cpu) {
        uae_log("QEMU: Set state %d ignored (CPU not initialized)\n", set_state);
        return;
    }
    uae_log("QEMU: Set state %d\n", set_state);
    qemu_uae_lock_if_needed();
    uae_log("QEMU: Set state %d (lock acquired)\n", set_state);
    if (set_state == PPC_CPU_STATE_PAUSED) {
        if (qemu_uae_ppc_in_cpu_thread()) {
            /* Self-pause: the single vCPU marks itself stopped and
             * returns without waiting; stock semantics are safe. */
            pause_all_vcpus();
        } else {
            qemu_uae_pause_all_vcpus();
        }
        state.cpu_state = PPC_CPU_STATE_PAUSED;
        uae_log("QEMU: Paused!\n");
        qemu_uae_log_cpu_state();
    } else if (set_state == PPC_CPU_STATE_RUNNING) {
        /*
         * qemu_uae_start() launches the main thread, which sets
         * RUN_STATE_RUNNING under the BQL without resuming the vCPU.
         * In WinUAE's start, map, reset, set_state sequence, an early
         * resume_all_vcpus() could return without starting the PPC.
         * The main thread does not retry it. Wait here before resuming.
         */
        qemu_uae_wait_until_started();
        resume_all_vcpus();
        state.cpu_state = PPC_CPU_STATE_RUNNING;
        uae_log("QEMU: Resumed!\n");
    }
    qemu_uae_unlock_if_needed();
}

/* Storage for callback functions set by UAE */

uae_log_function PPCAPI uae_log = NULL;
uae_ppc_io_mem_read_function PPCAPI uae_ppc_io_mem_read = NULL;
uae_ppc_io_mem_write_function PPCAPI uae_ppc_io_mem_write = NULL;
uae_ppc_io_mem_read64_function PPCAPI uae_ppc_io_mem_read64 = NULL;
uae_ppc_io_mem_write64_function PPCAPI uae_ppc_io_mem_write64 = NULL;
