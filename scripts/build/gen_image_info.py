#!/usr/bin/env python3
#
# Copyright (c) 2022, Nordic Semiconductor ASA
#
# SPDX-License-Identifier: Apache-2.0

'''
Script to generate image information files.

This script creates a image information header which can be included by a
second build system.
This allows a second stage build system to use image information from a Zephyr
build by including the generated header.

Information included in the image information header:
- Number of segments in the image
- Entry address of the image
- LMA address of each segment
- VMA address of each segment
- LMA adjusted of each segment if the LMA addresses has been adjusted after linking
- File size, memory size, flags, and loadable indicator of each segment
'''

import argparse
import re

from elftools.elf.constants import P_FLAGS, SH_FLAGS
from elftools.elf.elffile import ELFFile


def write_header(filename, segments, adjusted_lma, entry_address=0):
    content = []

    filename_we = re.sub(r'[\W]', '_', filename).upper()
    content.append(f'#ifndef {filename_we}_H')
    content.append(f'#define {filename_we}_H')
    content.append('')
    content.append(f'#define SEGMENT_NUM {len(segments)}')
    content.append(f'#define ADJUSTED_LMA {adjusted_lma}')
    content.append(f'#define IMAGE_ENTRY {hex(entry_address)}')

    for idx, segment in enumerate(segments):
        segment_header = segment['segment'].header
        hex_lma_addr = hex(segment_header.p_paddr)
        hex_vma_addr = hex(segment_header.p_vaddr)
        hex_size = hex(segment_header.p_filesz)
        hex_mem_size = hex(segment_header.p_memsz)
        hex_flags = hex(segment_header.p_flags)
        loadable = 1 if segment.get('loadable', segment_header.p_type == 'PT_LOAD') else 0
        hex_bin_lma = hex(segment.get('bin_lma', segment_header.p_paddr))
        hex_bin_size = hex(segment.get('bin_size', segment_header.p_filesz))

        content.append('')
        content.append(f'#define SEGMENT_LMA_ADDRESS_{idx} {hex_lma_addr}')
        content.append(f'#define SEGMENT_VMA_ADDRESS_{idx} {hex_vma_addr}')
        content.append(f'#define SEGMENT_SIZE_{idx} {hex_size}')
        content.append(f'#define SEGMENT_MEM_SIZE_{idx} {hex_mem_size}')
        content.append(f'#define SEGMENT_FLAGS_{idx} {hex_flags}')
        content.append(f'#define SEGMENT_LOADABLE_{idx} {loadable}')
        content.append(f'#define SEGMENT_BIN_LMA_ADDRESS_{idx} {hex_bin_lma}')
        content.append(f'#define SEGMENT_BIN_SIZE_{idx} {hex_bin_size}')

    content.append('')
    content.append(f'#endif /* {filename_we}_H */')

    with open(filename, 'w') as out_file:
        out_file.write('\n'.join(content))


def _is_loadable_segment(elffile, segment, entry_address):
    if segment.header.p_type != 'PT_LOAD':
        return False
    if elffile.num_sections() == 0 or segment.header.p_flags != P_FLAGS.PF_R:
        return True
    if segment.header.p_vaddr <= entry_address < segment.header.p_vaddr + segment.header.p_memsz:
        return True
    return any(
        (section.header.sh_flags & SH_FLAGS.SHF_ALLOC)
        and section.header.sh_size > 0
        and segment.section_in_segment(section)
        for section in elffile.iter_sections()
    )


def _segment_bin_range(elffile, segment, loadable):
    hdr = segment.header
    if not loadable or hdr.p_filesz == 0:
        return hdr.p_paddr, 0
    if elffile.num_sections() == 0:
        return hdr.p_paddr, hdr.p_filesz

    bin_start = None
    bin_end = 0
    seg_off = hdr.p_offset
    seg_end = seg_off + hdr.p_filesz
    for section in elffile.iter_sections():
        shdr = section.header
        if (
            (shdr.sh_flags & SH_FLAGS.SHF_ALLOC) == 0
            or shdr.sh_type == 'SHT_NOBITS'
            or shdr.sh_size == 0
            or not segment.section_in_segment(section)
            or shdr.sh_offset < seg_off
            or shdr.sh_offset + shdr.sh_size > seg_end
        ):
            continue
        sec_lma = hdr.p_paddr + (shdr.sh_offset - seg_off)
        sec_end = sec_lma + shdr.sh_size
        bin_start = sec_lma if bin_start is None else min(bin_start, sec_lma)
        bin_end = max(bin_end, sec_end)

    if bin_start is None:
        return hdr.p_paddr, 0
    return bin_start, bin_end - bin_start


def read_image_info(filename):
    with open(filename, 'rb') as elf_file:
        elffile = ELFFile(elf_file)
        entry_address = elffile.header.e_entry
        segments = []
        for segment_idx in range(elffile.num_segments()):
            segment = elffile.get_segment(segment_idx)

            # PT_GNU_STACK segment has no loadable details (i.e. zero LMA/VMA and size), so skip it.
            if segment.header.p_type == 'PT_GNU_STACK':
                continue

            loadable = _is_loadable_segment(elffile, segment, entry_address)
            bin_lma, bin_size = _segment_bin_range(elffile, segment, loadable)
            segments.append(
                {
                    'segment': segment,
                    'loadable': loadable,
                    'bin_lma': bin_lma,
                    'bin_size': bin_size,
                }
            )
    return segments, entry_address


def read_segments(filename):
    segments, _ = read_image_info(filename)
    return segments


def main():
    parser = argparse.ArgumentParser(
        description='''
    Process ELF file and extract image information.
    Create header file with extracted image information which can be included
    in other build systems.''',
        allow_abbrev=False,
    )

    parser.add_argument(
        '--header-file', required=True, help="""Header file to write with image data."""
    )
    parser.add_argument('--elf-file', required=True, help="""ELF File to process.""")
    parser.add_argument(
        '--adjusted-lma', required=False, default=0, help="""Adjusted LMA address value."""
    )
    args = parser.parse_args()

    segments, entry_address = read_image_info(args.elf_file)
    write_header(args.header_file, segments, args.adjusted_lma, entry_address)


if __name__ == "__main__":
    main()
