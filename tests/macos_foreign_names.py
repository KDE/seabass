#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# usage: macos_foreign_names.py out|back exfat|fat32 <raw device of a test image>
# Writes the names another computer could have written and a Mac cannot: files
# created as Cafx.mp3 and Cafex.mp3 are renamed in the raw directory entries to
# "Café.mp3" with the accent composed and decomposed, and the names of #489
# below PAIRS ("back" undoes it, so that
# a Mac can open them again to check their bytes). Run only by
# macos_on_volume.sh, which checks that the device is its own image.
import os
import struct
import sys

PAIRS = {'Cazx.mp3': 'CAF\u00c9.mp3', 'Cafx.mp3': 'Caf\u00e9.mp3', 'Cafex.mp3': 'Cafe\u0301.mp3'}
# #489: single characters that our table does not compose and CoreFoundation's
# NFC replaces (Angstrom sign, Ohm sign, a compatibility ideograph), a Korean
# syllable stored composed, and a Hebrew letter Unicode never composes again.
PAIRS.update({'Angx.mp3': '\u212b.mp3', 'Ohmx.mp3': '\u2126.mp3', 'Fa19x.mp3': '\ufa19.mp3',
              'Hanx.mp3': '\ud55c.mp3', 'Shinx.mp3': '\ufb2c.mp3'})
# #489, #487: beside CAF\u00c9.mp3, the same name in small letters with the
# accent decomposed, and U+00EA U+0323, which a Mac lists and cannot open.
PAIRS.update({'Cazex.mp3': 'cafe\u0301.mp3', 'Edotx.mp3': '\u00ea\u0323.mp3'})
# A folder named with the accent decomposed (Shinx.mp3 goes inside it too).
PAIRS.update({'Bjorky': 'Bjo\u0308rk'})
SIZE = 200 * 1024 * 1024


def u(name):
    return name.encode('utf-16le')


def roll(data, skip=()):
    total = 0
    for i, byte in enumerate(data):
        if i not in skip:
            total = (((total & 1) << 15) | (total >> 1)) + byte & 0xFFFF
    return total


def main():
    direction, filesystem, device = sys.argv[1:4]
    want = PAIRS if direction == 'out' else {new: old for old, new in PAIRS.items()}
    fd = os.open(device, os.O_RDWR)
    image = bytearray()
    while len(image) < SIZE:
        block = os.pread(fd, 1 << 20, len(image))
        if not block:
            break
        image += block
    dirty = set()
    done = 0
    for off in range(64, len(image) - 31, 32):
        entry = bytes(image[off:off + 32])
        if filesystem == 'exfat' and entry[0] == 0xC1 and image[off - 32] == 0xC0 and image[off - 64] == 0x85:
            name = entry[2:2 + 2 * image[off - 32 + 3]].decode('utf-16le', 'replace')
            new = want.get(name)
            if new is None:
                continue
            image[off + 2:off + 32] = u(new).ljust(30, b'\0')
            image[off - 32 + 3] = len(new)
            image[off - 32 + 4:off - 32 + 6] = struct.pack('<H', roll(u(new.upper())))
            length = (image[off - 63] + 1) * 32
            image[off - 62:off - 60] = struct.pack('<H', roll(image[off - 64:off - 64 + length], (2, 3)))
            dirty.update(range((off - 64) // 512, (off - 64 + length - 1) // 512 + 1))
            done += 1
        elif filesystem == 'fat32' and entry[11] == 0x0F and entry[0] == 0x41:
            # A long name of one entry: 13 characters, ended by 0, padded with 0xFFFF.
            at = [1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30]
            name = b''.join(entry[i:i + 2] for i in at).decode('utf-16le', 'replace').split('\0')[0]
            new = want.get(name)
            if new is None:
                continue
            chars = u(new) + b'\0\0' + b'\xff\xff' * 13
            for k, i in enumerate(at):
                image[off + i:off + i + 2] = chars[2 * k:2 * k + 2]
            dirty.add(off // 512)
            done += 1
    for sector in sorted(dirty):
        os.pwrite(fd, bytes(image[sector * 512:(sector + 1) * 512]), sector * 512)
    os.close(fd)
    print(f'renamed {done} names on the raw device ({direction})')
    if done == 0:
        sys.exit('no name was renamed')


main()
