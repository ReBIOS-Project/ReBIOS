#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# This file is part of ReBIOS.
# Copyright (C) 2026 Mintsuki and contributors
#
# ReBIOS is free software: you can redistribute it and/or modify it under the
# terms of the GNU General Public License version 2 as published by the Free
# Software Foundation.
#
# ReBIOS is distributed in the hope that it will be useful, but WITHOUT ANY
# WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
# FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
# details.
#
# You should have received a copy of the GNU General Public License along
# with ReBIOS. If not, see <https://www.gnu.org/licenses/>.

# gpu-lists.py <pci.ids> <amdgpu.ids> <Linux tree> <output.c> [report]: generates
# the lists of GPUs whose legacy Video BIOS is run or not. Integrated graphics
# and GPUs soldered to the board go by when they came out: those from before
# 2018 are allowed and later ones blocked, but for AMD's Vega APUs, which are
# allowed, 2018 standing in for the rule that the Video BIOS of graphics whose
# processors' firmware setups offer no CSM does not run. Cards for slots are
# allowed. The inputs are hwdata's pci.ids, libdrm's amdgpu.ids (which tell
# apart by revision the cards and soldered parts that share a device ID), and
# Linux's include/drm/intel/pciids.h.
import os
import re
import sys

# c_layout.py sits beside the generators, which leave no bytecode in the tree.
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from c_layout import NOTICE, count_decl, finish

INTEL = 0x8086
AMD = 0x1002
NVIDIA = 0x10de
ANY = -1

# Intel's integrated graphics by Linux's platform macros, from before 2018:
# Kaby Lake's but for Amber Lake's IDs, and the desktop Coffee Lake of October
# 2017. Valley View and Cherry View have no VT-d, so ReBIOS cannot run there.
INTEL_BEFORE = ['ILK', 'SNB', 'IVB', 'HSW', 'BDW', 'SKL', 'BXT', 'GLK', 'KBL',
                'CFL_S_GT1', 'CFL_S_GT2']
INTEL_AMBER_LAKE = ['AML_KBL_GT2', 'AML_CFL_GT2']
INTEL_LATER = ['CFL', 'WHL', 'CML', 'CNL', 'ICL', 'EHL', 'JSL', 'TGL', 'RKL',
               'ADLS', 'ADLP', 'ADLN', 'RPLS', 'RPLU', 'RPLP', 'ARL', 'MTL',
               'LNL', 'PTL', 'WCL', 'NVLS', 'NVLP'] + INTEL_AMBER_LAKE
# Only those pci.ids gives a model: "Intel Graphics" could be any of them.
INTEL_DISCRETE = re.compile(
    r'^(DG1|DG2|Battlemage \w+) \[(Arc( Pro)? [AB]\d|Iris Xe)')

# What pci.ids calls functions of GPUs that are not their graphics.
NOT_GRAPHICS = re.compile(
    r'(?i)audio|usb|ucsi|smbus|bridge|i2c|memory controller|ethernet|nvlink'
    r'|\bpsp\b|\bhost\b|pci express|switch|\broot\b|\bport\b|crypto|sensor'
    r'|thunderbolt')

SOLDERED = re.compile(r'^\w+M\b|Mobile|Max-Q|Laptop|Embedded')

# Pascal's mobile parts that came out from 2018 on. All other NVIDIA GPUs up to
# Pascal came out before.
NVIDIA_PASCAL_LATER = re.compile(
    r'MX[23]\d0|Max-Q|Quadro P(5200|4200|3200|600|620|500|520)\b')
NVIDIA_FIRST_TURING = 0x1e00

# AMD's device IDs from 1000h to 1FFFh are integrated graphics, the ones from
# before 2018 Kaveri's, 1300h-131Fh, around which Krackan Point's 1114h and the
# others from 2018 on lie. No GPU for a slot has them.
AMD_INTEGRATED_LATER = [(0x1000, 0x12ff), (0x1320, 0x1fff)]
# Among them, AMD's APUs with Vega graphics, from Raven Ridge to Barcelo, whose
# Video BIOS runs where the firmware's graphics output alone is stopped, as
# loader/video.c does.
AMD_VEGA_APUS = [0x15d8, 0x15dd, 0x15e7, 0x1636, 0x1638, 0x164c]

# All of AMD's other GPUs up to Fiji and Vega, the first RDNA device ID being
# 7310h, as older ones are numbered all over.
AMD_BEFORE_RDNA = [(0x0000, 0x72ff), (0x7300, 0x730f), (0x9000, 0x9fff)]
AMD_FIRST_RDNA = 0x7310
AMD_LAST_RDNA = 0x8fff
AMD_SOLDERED_NAME = re.compile(r'\d[A-Z]*M( XT)?\b|\d{4}S\b')
# Polaris and Vega parts that came out from 2018 on, for laptops.
AMD_LATER_NAME = re.compile(
    r'Vega M\b|Radeon (Pro )?Vega (16|20)\b|Radeon (RX )?5[456]0X\b|RX 640\b')

# Old or simple designs, up to the ones soldered to servers' boards, and,
# as an exception to writing nothing for hardware that only virtual machines
# have, Nephrite's standard VGA, whose Video BIOS ReBIOS is tested with.
OTHER_ALLOWED = [
    (0x1234, 0x1111, 0x1111, 'Nephrite standard VGA'),
    (0x1013, 0x0000, 0xffff, 'Cirrus Logic'),
    (0x1023, 0x0000, 0xffff, 'Trident'),
    (0x1039, 0x0000, 0xffff, 'SiS'),
    (0x102b, 0x0000, 0xffff, 'Matrox'),
    (0x121a, 0x0000, 0xffff, '3dfx'),
    (0x126f, 0x0000, 0xffff, 'Silicon Motion'),
    (0x18ca, 0x0000, 0xffff, 'XGI'),
    (0x1a03, 0x2000, 0x2000, 'ASPEED, on servers\' boards'),
    (0x5333, 0x0000, 0xffff, 'S3'),
]


def read_pci_ids(path):
    ids = {}
    version = '?'
    vendor = None
    for line in open(path, errors='replace'):
        m = re.match(r'^#\s*Version:\s*(\S+)', line)
        if m:
            version = m.group(1)
        if line.startswith('#') or not line.strip():
            continue
        m = re.match(r'^([0-9a-f]{4})  ', line)
        if m:
            vendor = int(m.group(1), 16)
            ids.setdefault(vendor, {})
            continue
        if line.startswith('C '):
            break
        m = re.match(r'^\t([0-9a-f]{4})  (.*)$', line)
        if m and vendor is not None:
            ids[vendor][int(m.group(1), 16)] = m.group(2).strip()
    return ids, version


def read_amdgpu_ids(path):
    rows = []
    for line in open(path, errors='replace'):
        m = re.match(
            r'^([0-9A-Fa-f]{4}),\s*([0-9A-Fa-f]{2}),\s*(.*)$', line.strip())
        if m:
            rows.append((int(m.group(1), 16), int(m.group(2), 16),
                         m.group(3).strip()))
    return rows


def read_intel_ids(path):
    text = open(path).read().replace('\\\n', ' ')
    macros = {}
    for m in re.finditer(r'#define INTEL_(\w+)_IDS\(MACRO__, \.\.\.\)\s+(.*)',
                         text):
        macros[m.group(1)] = m.group(2)

    def expand(name):
        found = []
        for t in re.finditer(r'MACRO__\(0x([0-9A-Fa-f]{4})|INTEL_(\w+)_IDS\(',
                             macros[name]):
            found += [int(t.group(1), 16)] if t.group(1) else expand(t.group(2))
        return found

    return expand


def clean(name):
    name = re.sub(r'\s+', ' ', name).encode('ascii', 'replace').decode()
    return name.replace('*/', '* /').replace('\\', '/')


def row(vendor, first, last, revision, name):
    rev = 'ANY' if revision == ANY else '%#04x' % revision
    return '    { %#06x, %#06x, %#06x, %s }, // %s' % (vendor, first, last, rev, clean(name))


def main():
    pci_ids, pci_version = read_pci_ids(sys.argv[1])
    amdgpu = read_amdgpu_ids(sys.argv[2])
    intel = read_intel_ids(sys.argv[3] + '/include/drm/intel/pciids.h')
    out = sys.argv[4]

    blocked = []
    allowed = []
    intel_names = pci_ids[INTEL]

    # Intel's integrated graphics.
    amber = {i for p in INTEL_AMBER_LAKE for i in intel(p)}
    before = {i for p in INTEL_BEFORE for i in intel(p)} - amber
    later = {i for p in INTEL_LATER for i in intel(p)} - before
    for i in sorted(before):
        allowed.append((INTEL, i, i, ANY, intel_names.get(i, 'Intel graphics')))
    for i in sorted(later):
        blocked.append((INTEL, i, i, ANY, intel_names.get(i, 'Intel graphics')))

    # Intel's discrete GPUs.
    for i, name in sorted(intel_names.items()):
        if INTEL_DISCRETE.match(name) and not NOT_GRAPHICS.search(name):
            soldered = re.search(r'\bA\d+M\b|Xe MAX|Mobile', name)
            (blocked if soldered else allowed).append(
                (INTEL, i, i, ANY, name)
            )

    # NVIDIA's.
    nvidia = pci_ids[NVIDIA]
    allowed.append((NVIDIA, 0x0000, NVIDIA_FIRST_TURING - 1, ANY,
                    'Up to Pascal, but for those blocked'))
    for i, name in sorted(nvidia.items()):
        if NOT_GRAPHICS.search(name):
            continue
        if i < NVIDIA_FIRST_TURING:
            if SOLDERED.search(name) and NVIDIA_PASCAL_LATER.search(name):
                blocked.append((NVIDIA, i, i, ANY, name))
        elif SOLDERED.search(name):
            blocked.append((NVIDIA, i, i, ANY, name))
        else:
            allowed.append((NVIDIA, i, i, ANY, name))

    # AMD's.
    for first, last in AMD_INTEGRATED_LATER:
        start = first
        for device in [d for d in AMD_VEGA_APUS if first <= d <= last] + [last + 1]:
            if start < device:
                blocked.append((AMD, start, device - 1, ANY,
                                'Integrated graphics after Kaveri'))
            start = device + 1
    for first, last in AMD_BEFORE_RDNA:
        allowed.append((AMD, first, last, ANY, 'Up to Fiji and Vega, but for '
                        'those blocked'))
    for device in AMD_VEGA_APUS:
        allowed.append((AMD, device, device, ANY,
                        pci_ids[AMD].get(device, 'Vega APU')))
    for device, revision, name in amdgpu:
        if any(first <= device <= last for first, last in AMD_INTEGRATED_LATER):
            continue
        if device < AMD_FIRST_RDNA or device > AMD_LAST_RDNA:
            if AMD_LATER_NAME.search(name):
                blocked.append((AMD, device, device, revision, name))
        elif AMD_SOLDERED_NAME.search(name):
            blocked.append((AMD, device, device, revision, name))
        else:
            allowed.append((AMD, device, device, revision, name))

    # Others.
    for vendor, first, last, name in OTHER_ALLOWED:
        allowed.append((vendor, first, last, ANY, name))

    text = '\n'.join(NOTICE) + '\n'
    text += ('\n// Generated by tools/gpu-lists.py from pci.ids %s, libdrm\'s\n// amdgpu.ids, and '
             'Linux 7.3.8\'s include/drm/intel/pciids.h.\n\n' % pci_version)
    text += ('#include <stddef.h>\n#include <loader/gpu_lists.h>\n#include <lib/util.h>\n\n'
             '#define ANY GPU_LISTS_ANY_REVISION\n\n')
    text += 'const struct gpu_lists_id gpu_lists_vbios_blocklist[] = {\n'
    text += '\n'.join(row(*e) for e in blocked) + '\n};\n\n'
    text += '\n'.join(count_decl('gpu_lists_vbios_blocklist_count', 'gpu_lists_vbios_blocklist'))
    text += '\n\nconst struct gpu_lists_id gpu_lists_vbios_allowlist[] = {\n'
    text += '\n'.join(row(*e) for e in allowed) + '\n};\n\n'
    text += '\n'.join(count_decl('gpu_lists_vbios_allowlist_count', 'gpu_lists_vbios_allowlist'))
    open(out, 'w').write(finish(text + '\n'))

    if len(sys.argv) > 5:
        with open(sys.argv[5], 'w') as f:
            for title, rows in (('BLOCKED', blocked), ('ALLOWED', allowed)):
                f.write('== %s %d\n' % (title, len(rows)))
                for vendor, first, last, revision, name in rows:
                    f.write('%04x %04x-%04x %3d %s\n' % (
                        vendor, first, last, revision, clean(name)))


main()
