.. SPDX-License-Identifier: GPL-2.0-or-later

StarFive VisionFive 2 (``visionfive2``)
=======================================

Use ``qemu-system-riscv64 -M visionfive2`` to run supervisor firmware or
a Linux kernel on a model of the StarFive JH7110 with DRAM already set
up. The default RAM size is 8 GiB. Use ``-m 2G`` or ``-m 4G`` for the
smaller boards.

Booting a payload
-----------------

The reset stub starts the bundled OpenSBI firmware at ``0x40000000``.
OpenSBI passes the boot hart ID in ``a0`` and a pointer to the generated
device tree in ``a1``. Link an S-mode payload at ``0x40200000`` and put its
entry point at the beginning of the image. For example::

  qemu-system-riscv64 -M visionfive2 -nographic -kernel payload.elf

To attach an NVMe namespace and a USB disk, add the following options
with two existing raw disk images::

  -drive if=none,id=n,file=nvme.raw,format=raw,snapshot=on \
  -device nvme,drive=n,serial=VF2NVME \
  -device qemu-xhci,id=xhci \
  -drive if=none,id=u,file=usb.raw,format=raw,snapshot=on \
  -device usb-storage,bus=xhci.0,drive=u

A Linux kernel with built-in generic PCI host, xHCI, USB storage, SCSI
disk and filesystem drivers can use a filesystem on the whole USB disk
with ``-kernel Image -append 'console=ttyS0,115200 root=/dev/sda rootwait'``.

Hardware model
--------------

* Hart 0 models the S7 monitor and is disabled in the device tree.
  Harts 1 through 4 model the U74 application cores with Sv39. Both
  profiles use QEMU's privileged ISA 1.12 to enable Zba and Zbb.
* The CLINT uses a 4 MHz timebase. The PLIC provides nine contexts.
* UART0 at ``0x10000000`` has 32-bit registers spaced four bytes apart
  and a 24 MHz input clock. It implements the 16550 interface.
* DRAM starts at ``0x40000000`` and is also visible at ``0x440000000``.
  The two mappings share storage. Cache maintenance is not simulated.
* PCIe port 0 presents a preconfigured generic ECAM host at
  ``0x940000000`` with buses 0 to 15, memory windows at ``0x30000000``
  and ``0x900000000``, and shared INTx on PLIC input 56.
* HDMI shows the primary plane of the first output of the DC8200 display
  controller. There is a picture only after software has set up the clocks,
  resets, power domain, pins, supplies of the AXP15060 on I2C bus 5, HDMI PHY
  and timing. ``-d guest_errors`` tells what is missing.
  Change the monitor with ``-global jh7110-display.xres=1920``, ``yres``,
  or ``connected=off``. The device tree marks the display as disabled,
  because the rest of the clock controllers is not implemented.
* OpenSBI reset and shutdown use a QEMU test device at ``0x100000``.

The model omits the vendor boot ROM, DDR training, flash, SD/eMMC,
Ethernet, GPU, MIPI and HDMI audio. Clocks, pin control and the PMIC
affect only the display. PCIe link
training, PLDA registers, MSI and the second PCIe port are absent.
Use the generated device tree to describe the emulated devices.
