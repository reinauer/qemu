#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

from qemu_test import Asset, LinuxKernelTest


class VisionFive2(LinuxKernelTest):
    """Boot from USB through the PCIe host and the shared INTx line."""

    BASE = ('https://raw.githubusercontent.com/danielhb/qemu-machine-boot/'
            'master/riscv/images/virt64/buildroot/')
    ASSET_KERNEL = Asset(
        BASE + 'Image',
        '6bacc876c769c1bb6057d2bf549eba67fbe83916e8223f9fe21c8e8fff665a36')
    ASSET_ROOTFS = Asset(
        BASE + 'rootfs.ext2',
        'f00bb88749f945d80675540a1338bd1ccb226574685a5b6c65ab44027d0411a8')

    def test_usb_root(self):
        self.set_machine('visionfive2')
        self.require_device('qemu-xhci')
        self.require_device('usb-storage')
        rootfs = self.ASSET_ROOTFS.fetch()
        self.vm.set_console()
        self.vm.add_args('-kernel', self.ASSET_KERNEL.fetch(),
                         '-append', 'console=ttyS0,115200 earlycon=sbi '
                         'ro root=/dev/sda rootwait init=/bin/sh',
                         '-device', 'qemu-xhci,id=xhci',
                         '-drive', f'file={rootfs},format=raw,readonly=on,'
                         'if=none,id=rootfs',
                         '-device', 'usb-storage,bus=xhci.0,drive=rootfs')
        self.vm.launch()
        self.wait_for_console_pattern('Machine model: StarFive VisionFive 2')
        self.wait_for_console_pattern('smp: Brought up 1 node, 4 CPUs')
        self.wait_for_console_pattern('ECAM at [mem 0x940000000-0x940ffffff]')
        self.wait_for_console_pattern('USB Mass Storage device detected')
        self.wait_for_console_pattern('VFS: Mounted root')
        self.wait_for_console_pattern('Run /bin/sh as init process')


if __name__ == '__main__':
    LinuxKernelTest.main()
