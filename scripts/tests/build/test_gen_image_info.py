# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import struct
import subprocess
import sys
from pathlib import Path

GEN_IMAGE_INFO = Path(__file__).resolve().parents[3] / "scripts/build/gen_image_info.py"

BASE = 0x40000000
CODE = bytes.fromhex("1f 20 03 d5 c0 03 5f d6")  # AArch64 nop; ret
DATA = b"image data"

PT_LOAD = 1
PT_TLS = 7
PT_GNU_STACK = 0x6474E551
PF_X = 1
PF_W = 2
PF_R = 4
SHT_PROGBITS = 1
SHT_STRTAB = 3
SHF_ALLOC = 2
SHF_EXECINSTR = 4


def elf_header(entry, phnum, shoff=0, shnum=0):
    """Return a little-endian ELF64 AArch64 executable header."""
    ident = b"\x7fELF\x02\x01\x01".ljust(16, b"\0")
    shstrndx = shnum - 1 if shnum else 0
    fields = (ident, 2, 183, 1, entry, 64, shoff, 0, 64, 56, phnum, 64, shnum, shstrndx)
    return struct.pack("<16sHHIQQQIHHHHHH", *fields)


def segment(p_type, flags, offset, address, file_size, memory_size, load=None):
    """Return an ELF64 program header; the load address defaults to the virtual address."""
    load = address if load is None else load
    return struct.pack("<IIQQQQQQ", p_type, flags, offset, address, load, file_size, memory_size, 4)


def section(sh_type, flags, address, offset, size, align):
    """Return an ELF64 section header."""
    return struct.pack("<IIQQQQIIQQ", 1, sh_type, flags, address, offset, size, 0, 0, align, 0)


def gen_image_info(tmp_path, elf):
    """Run gen_image_info.py on an ELF image and return the generated macros."""
    elf_path = tmp_path / "image.elf"
    header_path = tmp_path / "zephyr_image_info.h"
    elf_path.write_bytes(elf)
    result = subprocess.run(
        [
            sys.executable,
            str(GEN_IMAGE_INFO),
            "--elf-file",
            str(elf_path),
            "--header-file",
            str(header_path),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == 0, result.stdout + result.stderr
    macros = {}
    for line in header_path.read_text(encoding="utf-8").splitlines():
        if line.startswith("#define ") and len(line.split()) == 3:
            _, name, value = line.split()
            macros[name] = value
    return macros


def test_sectionless_image_exports_segment_fields(tmp_path):
    """Every PT_LOAD of a sectionless image is loadable and keeps its addresses and sizes."""
    header = elf_header(BASE + 4, 2)
    code = segment(PT_LOAD, PF_R | PF_X, 0x100, BASE, len(CODE), len(CODE))
    data = segment(PT_LOAD, PF_R, 0x108, 0x50000000, len(DATA), 0x1000, load=BASE + 16)
    elf = (header + code + data).ljust(0x100, b"\0") + CODE + DATA

    macros = gen_image_info(tmp_path, elf)

    assert macros["SEGMENT_NUM"] == "2"
    assert macros["IMAGE_ENTRY"] == hex(BASE + 4)
    assert macros["SEGMENT_LMA_ADDRESS_0"] == hex(BASE)
    assert macros["SEGMENT_VMA_ADDRESS_0"] == hex(BASE)
    assert macros["SEGMENT_SIZE_0"] == hex(len(CODE))
    assert macros["SEGMENT_MEM_SIZE_0"] == hex(len(CODE))
    assert macros["SEGMENT_FLAGS_0"] == hex(PF_R | PF_X)
    assert macros["SEGMENT_LOADABLE_0"] == "1"
    assert macros["SEGMENT_LMA_ADDRESS_1"] == hex(BASE + 16)
    assert macros["SEGMENT_VMA_ADDRESS_1"] == hex(0x50000000)
    assert macros["SEGMENT_SIZE_1"] == hex(len(DATA))
    assert macros["SEGMENT_MEM_SIZE_1"] == hex(0x1000)
    assert macros["SEGMENT_FLAGS_1"] == hex(PF_R)
    assert macros["SEGMENT_LOADABLE_1"] == "1"


def test_lld_layout_keeps_segment_numbering_and_marks_loadable(tmp_path):
    """Only PT_GNU_STACK is dropped; header-only and non-PT_LOAD segments are not loadable."""
    names = b"\0.text\0.shstrtab\0"
    names_offset = 0x180 + len(CODE)
    shoff = (names_offset + len(names) + 7) & ~7
    sections = [
        bytes(64),
        section(SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, BASE, 0x180, len(CODE), 4),
        section(SHT_STRTAB, 0, 0, names_offset, len(names), 1),
    ]
    # LLD emits a read-only PT_LOAD that covers only the ELF headers, and a writable
    # PT_LOAD that carries no allocated section.
    segments = [
        segment(PT_LOAD, PF_R, 0, 0x200000, 0xB0, 0xB0),
        segment(PT_LOAD, PF_R | PF_W, 0, BASE + 0x1000, 0, 0x100),
        segment(PT_LOAD, PF_R | PF_X, 0x180, BASE, len(CODE), len(CODE)),
        segment(PT_TLS, PF_R, 0x180, BASE, 0, 8),
        segment(PT_GNU_STACK, PF_R | PF_W, 0, 0, 0, 0),
    ]
    elf = (elf_header(BASE + 4, len(segments), shoff, len(sections)) + b"".join(segments)).ljust(
        0x180, b"\0"
    )
    elf = (elf + CODE + names).ljust(shoff, b"\0") + b"".join(sections)

    macros = gen_image_info(tmp_path, elf)

    assert macros["SEGMENT_NUM"] == "4"
    assert macros["IMAGE_ENTRY"] == hex(BASE + 4)
    assert macros["SEGMENT_LOADABLE_0"] == "0"
    assert macros["SEGMENT_LOADABLE_1"] == "1"
    assert macros["SEGMENT_LOADABLE_2"] == "1"
    assert macros["SEGMENT_LOADABLE_3"] == "0"
    assert "SEGMENT_LOADABLE_4" not in macros


def test_segment_bin_range_excludes_elf_headers(tmp_path):
    """SEGMENT_BIN_* reflects actual copied SHF_ALLOC sections rather than leading ELF headers."""
    names = b"\0.text\0.shstrtab\0"
    text_offset = 0x100
    names_offset = text_offset + len(CODE)
    shoff = (names_offset + len(names) + 7) & ~7
    sections = [
        bytes(64),
        section(
            SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, BASE + text_offset, text_offset, len(CODE), 4
        ),
        section(SHT_STRTAB, 0, 0, names_offset, len(names), 1),
    ]
    segments = [
        segment(PT_LOAD, PF_R | PF_X, 0, BASE, text_offset + len(CODE), text_offset + len(CODE)),
    ]
    hdr = elf_header(BASE + text_offset, len(segments), shoff, len(sections))
    elf = (hdr + b"".join(segments)).ljust(text_offset, b"\0")
    elf = (elf + CODE + names).ljust(shoff, b"\0") + b"".join(sections)

    macros = gen_image_info(tmp_path, elf)

    assert macros["SEGMENT_LMA_ADDRESS_0"] == hex(BASE)
    assert macros["SEGMENT_SIZE_0"] == hex(text_offset + len(CODE))
    assert macros["SEGMENT_BIN_LMA_ADDRESS_0"] == hex(BASE + text_offset)
    assert macros["SEGMENT_BIN_SIZE_0"] == hex(len(CODE))
