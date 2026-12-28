#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise Niagara without an external hypervisor or guest firmware."""

from pathlib import Path
import shutil
import subprocess

from qemu_test import QemuSystemTest, wait_for_console_pattern


class NiagaraTest(QemuSystemTest):
    timeout = 15

    def test_real_and_hstick(self):
        self.set_machine('niagara')
        self.require_accelerator('tcg')
        for prefix in ('sparc64-linux-gnu-', 'sparc64-elf-'):
            if shutil.which(prefix + 'as') and shutil.which(prefix + 'objcopy'):
                break
        else:
            self.skipTest('Requires SPARC64 binutils')

        source = Path(__file__).with_name('niagara.S')
        obj = self.scratch_file('reset.o')
        subprocess.run([prefix + 'as', '-64', '-Av9v', '-o', obj, source],
                       check=True)
        subprocess.run([prefix + 'objcopy', '-O', 'binary', obj,
                        self.scratch_file('reset.bin')], check=True)
        for name in ('1up-md.bin', '1up-hv.bin', 'nvram1', 'q.bin',
                     'openboot.bin'):
            Path(self.scratch_file(name)).write_bytes(b'\0')
        self.vm.set_console()
        self.vm.add_args('-accel', 'tcg', '-L', self.workdir)
        self.vm.launch()
        wait_for_console_pattern(self, 'OK', 'FAIL')


if __name__ == '__main__':
    QemuSystemTest.main()
