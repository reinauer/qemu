/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Minimal sun4v reset ROM. Each trap vector is relative to HTBA. */
        .text
        .org 0x20
        ba      start
         nop
        .org 0x40
        ba      start
         nop

        .org 0x3f * 32
        ba      real_miss
         nop
        .org 0x5e * 32
        ba      hstick
         nop

        .org 0x4000
start:
        wrpr    %g0, 4, %pstate
        wrpr    %g0, 1, %tl
        wrpr    %g0, 1, %gl
        wrhpr   %g0, 0x804, %hpstate  ! T1 bit 11 and HPRIV
        setx    0xfff0000000, %g1, %g2
        wrhpr   %g2, 0, %htba

        ! Map guest PC to the ROM page at offset 0x6000.
        set     0x400000, %g1
        mov     0x30, %g2
        mov     0x400, %g3
        setx    0x800000fff0006100, %g4, %g5
        stxa    %g1, [%g2] 0x50
        stxa    %g5, [%g3] 0x55
        membar  #Sync

        ! Same data address, two translations, distinct backing pages.
        set     0x100000, %g4
        mov     11, %g5
        stw     %g5, [%g4]
        set     0x102000, %g4
        mov     22, %g5
        stw     %g5, [%g4]
        setx    0x8000000000100100, %g4, %g5
        stxa    %g1, [%g2] 0x58
        stxa    %g5, [%g3] 0x5d
        membar  #Sync
        mov     0x608, %g3
        setx    0x8000000000102100, %g4, %g5
        stxa    %g1, [%g2] 0x58
        stxa    %g5, [%g3] 0x5d
        membar  #Sync
        mov     8, %g3
        ldxa    [%g3] 0x5e, %g4
        srlx    %g4, 56, %g4
        and     %g4, 0x17, %g4
        cmp     %g4, 0x17
        bne     fail
         nop

        mov     12, %g2
        stxa    %g2, [%g0] 0x45
        membar  #Sync
        wrpr    %g0, 15, %pil
        wrhpr   %g0, 0, %htstate
        wrpr    %g0, 0x400, %tstate
        wrpr    %g1, 0, %tpc
        wrpr    %g1, 4, %tnpc
        retry

real_miss:
        rdpr    %tpc, %g1
        set     0x400040, %g2
        cmp     %g1, %g2
        bne     fail
         nop
        rd      %asr24, %g1
        set     100000, %g2
        add     %g1, %g2, %g1
        sllx    %g1, 1, %g1
        srlx    %g1, 1, %g1
        wrhpr   %g1, 0, %hstick_cmpr
        done

hstick:
        rdhpr   %hintp, %g1
        andcc   %g1, 1, %g0
        bz      fail
         nop
        wrhpr   %g0, 0, %hintp
        rdhpr   %hintp, %g1
        brnz    %g1, fail
         nop
        setx    0x1f10000000, %g1, %g2
        mov     'O', %g1
        stb     %g1, [%g2]
        mov     'K', %g1
        ba      finish
         stb    %g1, [%g2]
fail:
        setx    0x1f10000000, %g1, %g2
        mov     'F', %g1
        stb     %g1, [%g2]
        mov     'A', %g1
        stb     %g1, [%g2]
        mov     'I', %g1
        stb     %g1, [%g2]
        mov     'L', %g1
        stb     %g1, [%g2]
finish:
        mov     10, %g1
        stb     %g1, [%g2]
1:      ba      1b
         nop

        .org 0x6000
guest:
        set     0x400000, %g1
        lduw    [%g1], %g2
        cmp     %g2, 11
        bne     bad_data
         nop
        lduwa   [%g1] 0x14, %g2
        cmp     %g2, 22
        bne     bad_data
         nop
        ba      unmapped
         sethi  %hi(0x402000), %g1
bad_data:
        lduwa   [%g0] 0x14, %g2

        .org 0x6040
unmapped:
        lduwa   [%g1] 0x14, %g2
        ! Only an independent hypervisor interrupt can stop this guest.
2:      ba      2b
         nop
