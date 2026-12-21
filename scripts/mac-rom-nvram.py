#!/usr/bin/env python3
#
# SPDX-License-Identifier: GPL-2.0-or-later
#
"""
List or change the Open Firmware variables in the NVRAM of a New World
Mac's Boot ROM image, such as a dump of a Mac mini G4's 1 MiB flash.

The NVRAM is two 8 KiB banks at 0x4000 and 0x6000 of the image (Core99
layout).  Each bank has a generation count at byte 20 and an Adler-32
checksum, at byte 16, of everything from byte 20 on; the firmware uses
the valid bank with the higher generation.  The variables are NUL
separated name=value strings in the bank's "common" partition.

A copy that boots slb from the CD (the second drive on ata-6) on its own:

  mac-rom-nvram.py rom.bin rom-cd.bin 'boot-device=cd:,\\slb'

One that stops at the firmware's prompt, on the serial port, for -serial:

  mac-rom-nvram.py rom.bin rom-serial.bin 'auto-boot?=false' \\
    input-device=/pci@f2000000/mac-io@17/escc@13000/ch-a@13020 \\
    output-device=/pci@f2000000/mac-io@17/escc@13000/ch-a@13020
"""

import argparse
import struct
import sys
import zlib

BANKS = (0x4000, 0x6000)
BANK_SIZE = 0x2000


def bank_generation(rom, bank):
    return struct.unpack('>I', rom[bank + 20:bank + 24])[0]


def bank_valid(rom, bank):
    stored = struct.unpack('>I', rom[bank + 16:bank + 20])[0]
    return zlib.adler32(bytes(rom[bank + 20:bank + BANK_SIZE])) == stored


def find_common(bank):
    """Return the offset and length of the bank's "common" partition."""
    off = 0
    while off + 16 <= BANK_SIZE:
        length = struct.unpack('>H', bank[off + 2:off + 4])[0] * 16
        if length == 0:
            break
        if bank[off + 4:off + 16].rstrip(b'\0') == b'common':
            return off, length
        off += length
    sys.exit('no "common" partition in the NVRAM')


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('input', help='Boot ROM image')
    parser.add_argument('output', nargs='?',
                        help='image to write with the changes')
    parser.add_argument('settings', nargs='*', metavar='name=value',
                        help='variable to set (\\n in the value: newline)')
    parser.add_argument('-l', '--list', action='store_true',
                        help='list the variables')
    args = parser.parse_args()

    with open(args.input, 'rb') as f:
        rom = bytearray(f.read())
    if len(rom) < BANKS[-1] + BANK_SIZE:
        sys.exit('%s is too small for a Boot ROM image' % args.input)

    valid = [b for b in BANKS if bank_valid(rom, b)] or list(BANKS)
    best = max(valid, key=lambda b: bank_generation(rom, b))
    bank = bytearray(rom[best:best + BANK_SIZE])
    off, length = find_common(bank)
    body = bank[off + 16:off + length]
    pairs = [p for p in bytes(body).split(b'\0') if p]
    names = [p.split(b'=', 1)[0] for p in pairs]

    if args.list or not args.output:
        for p in pairs:
            print(p.decode('latin-1'))
        if not args.output:
            return

    for setting in args.settings:
        if '=' not in setting:
            sys.exit('%s: not name=value' % setting)
        name, value = setting.split('=', 1)
        pair = (name + '=' + value.replace('\\n', '\n')).encode('latin-1')
        if name.encode('latin-1') in names:
            pairs[names.index(name.encode('latin-1'))] = pair
        else:
            pairs.append(pair)
            names.append(name.encode('latin-1'))

    new = b'\0'.join(pairs) + b'\0'
    if len(new) > len(body):
        sys.exit('the "common" partition is full')
    bank[off + 16:off + length] = new + b'\0' * (len(body) - len(new))

    # Write both banks, the second with the higher generation
    gen = max(bank_generation(rom, b) for b in BANKS)
    for i, b in enumerate(BANKS):
        copy = bytearray(bank)
        copy[20:24] = struct.pack('>I', gen + 1 + i)
        copy[16:20] = struct.pack('>I', zlib.adler32(bytes(copy[20:])))
        rom[b:b + BANK_SIZE] = copy

    with open(args.output, 'wb') as f:
        f.write(rom)


if __name__ == '__main__':
    main()
