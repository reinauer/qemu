/*
 * QEMU ATI SVGA emulation
 * Command processor: packets written to the PIO command FIFO
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "ati_int.h"
#include "ati_regs.h"
#include "qemu/log.h"
#include "trace.h"

void ati_cp_reset(ATIVGAState *s)
{
    s->cp.header = 0;
    s->cp.left = 0;
    s->cp.len = 0;
}

static void ati_cp_reg_write(ATIVGAState *s, uint32_t reg, uint32_t data)
{
    /* A packet cannot feed the FIFO it came from */
    if (reg >= PM4_FIFO_DATA_EVEN && reg < PM4_FIFO_END) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ati_cp: packet writes to the FIFO at 0x%x\n", reg);
        return;
    }
    ati_reg_write(s, reg, data);
}

/*
 * HOSTDATA_BLT without a GUI_MASTER_CNTL: the source colours, the
 * destination as Y/X and height/width, the count and the data; the rest
 * of the blit is set up in the registers.
 */
static void ati_cp_hostdata_blt(ATIVGAState *s, const uint32_t *d,
                                unsigned int len)
{
    unsigned int count;

    if (len < 5) {
        qemu_log_mask(LOG_GUEST_ERROR, "ati_cp: short HOSTDATA_BLT\n");
        return;
    }
    s->regs.dp_src_frgd_clr = d[0];
    s->regs.dp_src_bkgd_clr = d[1];
    s->regs.dst_x = d[2] & 0x3fff;
    s->regs.dst_y = (d[2] >> 16) & 0x3fff;
    s->regs.dst_width = d[3] & 0x3fff;
    s->regs.dst_height = (d[3] >> 16) & 0x3fff;
    count = MIN(d[4], len - 5);
    ati_2d_host_blt(s, d + 5, count);
}

static void ati_cp_packet3(ATIVGAState *s)
{
    ATICPState *cp = &s->cp;
    uint32_t op = CP_PACKET3_OPCODE(cp->header);

    trace_ati_cp_packet3(op, cp->len);
    switch (op) {
    case CP_PACKET3_NOP:
    case CP_PACKET3_WAIT_FOR_IDLE:
        break;
    case CP_PACKET3_HOSTDATA_BLT:
        if (cp->header & 0x8000) {
            qemu_log_mask(LOG_UNIMP,
                          "ati_cp: HOSTDATA_BLT with GUI_MASTER_CNTL\n");
            break;
        }
        ati_cp_hostdata_blt(s, cp->data, cp->len);
        break;
    case CP_PACKET3_SET_SCISSORS:
        if (cp->len >= 2) {
            ati_reg_write(s, SC_TOP_LEFT, cp->data[0]);
            ati_reg_write(s, SC_BOTTOM_RIGHT, cp->data[1]);
        }
        break;
    case CP_PACKET3_3D_DRAW_IMMD:
        ati_3d_draw_immd(s, cp->data, cp->len);
        break;
    case CP_PACKET3_3D_DRAW_IMMD_2:
        ati_3d_draw_immd_2(s, cp->data, cp->len);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "ati_cp: packet 3 opcode 0x%02x\n",
                      (cp->header >> 8) & 0xff);
        break;
    }
}

void ati_cp_fifo_write(ATIVGAState *s, uint32_t data)
{
    ATICPState *cp = &s->cp;

    if (!cp->left) {
        /* A new packet */
        switch (CP_PACKET_TYPE(data)) {
        case 0:
            cp->reg = CP_PACKET0_REG(data);
            cp->left = CP_PACKET_COUNT(data);
            break;
        case 1:
            cp->left = 2;
            break;
        case 2:
            /* filler */
            return;
        case 3:
            cp->left = CP_PACKET_COUNT(data);
            break;
        }
        cp->header = data;
        cp->len = 0;
        return;
    }

    cp->left--;
    switch (CP_PACKET_TYPE(cp->header)) {
    case 0:
        ati_cp_reg_write(s, cp->reg, data);
        if (!(cp->header & CP_PACKET0_ONE_REG_WR)) {
            cp->reg += 4;
        }
        break;
    case 1:
        ati_cp_reg_write(s, cp->len ? CP_PACKET1_REG1(cp->header) :
                         CP_PACKET1_REG0(cp->header), data);
        cp->len++;
        break;
    case 3:
        cp->data[cp->len++] = data;
        if (!cp->left) {
            ati_cp_packet3(s);
        }
        break;
    }
}
