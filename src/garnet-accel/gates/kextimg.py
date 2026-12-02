# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
"""Minimal x86_64 Mach-O reader for linked GarnetAccel kext binaries."""

from __future__ import annotations

import struct
from dataclasses import dataclass

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_X86_64 = 0x01000007

LC_SYMTAB = 0x02
LC_DYSYMTAB = 0x0B
LC_SEGMENT_64 = 0x19

N_STAB = 0xE0
N_TYPE = 0x0E
N_UNDF = 0x00


@dataclass(frozen=True)
class Segment64:
    name: str
    vmaddr: int
    vmsize: int
    fileoff: int
    filesize: int
    maxprot: int
    initprot: int


@dataclass(frozen=True)
class Symbol64:
    name: str
    ntype: int
    nsect: int
    ndesc: int
    nvalue: int

    @property
    def is_stab(self) -> bool:
        return (self.ntype & N_STAB) != 0

    @property
    def is_undef(self) -> bool:
        return (not self.is_stab) and ((self.ntype & N_TYPE) == N_UNDF)

    @property
    def is_defined(self) -> bool:
        return (not self.is_stab) and ((self.ntype & N_TYPE) != N_UNDF)


@dataclass(frozen=True)
class RelocEntry:
    address: int
    symbolnum: int
    pcrel: bool
    length: int
    extern: bool
    rtype: int


class KextImage:
    """Read-only parser for an x86_64 Mach-O MH_KEXT_BUNDLE image."""

    def __init__(self, path: str) -> None:
        self.path = path
        with open(path, "rb") as fh:
            self.data = fh.read()
        if len(self.data) < 32:
            raise ValueError(f"{path}: truncated mach_header_64")

        magic, cputype, _, filetype, ncmds, sizeofcmds, _, _ = struct.unpack_from(
            "<8I", self.data, 0
        )
        if magic != MH_MAGIC_64:
            raise ValueError(f"{path}: unexpected Mach-O magic 0x{magic:08x}")
        if cputype != CPU_TYPE_X86_64:
            raise ValueError(f"{path}: unexpected CPU type 0x{cputype:08x}")
        self.filetype = filetype

        cmd_end = 32 + sizeofcmds
        if cmd_end > len(self.data):
            raise ValueError(f"{path}: load commands exceed file size")

        self.segments: list[Segment64] = []
        self.syms: list[Symbol64] = []
        self.extrels: list[RelocEntry] = []
        self.locrels: list[RelocEntry] = []
        self.sect_relocs: list[tuple[int, RelocEntry]] = []

        symtab: tuple[int, int, int, int] | None = None
        dysym: tuple[int, int, int, int] | None = None

        pos = 32
        for _ in range(ncmds):
            if pos + 8 > cmd_end:
                raise ValueError(f"{path}: truncated load command")
            cmd, cmdsize = struct.unpack_from("<II", self.data, pos)
            if cmdsize < 8 or pos + cmdsize > cmd_end:
                raise ValueError(f"{path}: invalid load command size {cmdsize}")

            if cmd == LC_SEGMENT_64:
                if cmdsize < 72:
                    raise ValueError(f"{path}: truncated LC_SEGMENT_64")
                raw_name = self.data[pos + 8 : pos + 24]
                segname = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="replace")
                vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, _ = (
                    struct.unpack_from("<4Q4I", self.data, pos + 24)
                )
                self.segments.append(
                    Segment64(segname, vmaddr, vmsize, fileoff, filesize, maxprot, initprot)
                )
                spos = pos + 72
                for _ in range(nsects):
                    if spos + 80 > pos + cmdsize:
                        raise ValueError(f"{path}: truncated section_64")
                    s_addr, _, _, _, reloff, nreloc = struct.unpack_from(
                        "<2Q4I", self.data, spos + 32
                    )
                    if nreloc > 0 and reloff > 0:
                        for ent in self._parse_relocs(reloff, nreloc):
                            self.sect_relocs.append((s_addr, ent))
                    spos += 80
            elif cmd == LC_SYMTAB:
                if cmdsize < 24:
                    raise ValueError(f"{path}: truncated LC_SYMTAB")
                symtab = struct.unpack_from("<4I", self.data, pos + 8)
            elif cmd == LC_DYSYMTAB:
                if cmdsize < 80:
                    raise ValueError(f"{path}: truncated LC_DYSYMTAB")
                dysym = struct.unpack_from("<4I", self.data, pos + 64)

            pos += cmdsize

        if symtab is not None:
            symoff, nsyms, stroff, strsize = symtab
            strtab = self.data[stroff : stroff + strsize]
            for i in range(nsyms):
                off = symoff + i * 16
                strx, ntype, nsect, ndesc, nvalue = struct.unpack_from("<IBBHQ", self.data, off)
                if strx < len(strtab):
                    nul = strtab.find(b"\x00", strx)
                    raw = strtab[strx:] if nul < 0 else strtab[strx:nul]
                    name = raw.decode("utf-8", errors="replace")
                else:
                    name = ""
                self.syms.append(Symbol64(name, ntype, nsect, ndesc, nvalue))

        if dysym is not None:
            extreloff, nextrel, locreloff, nlocrel = dysym
            if nextrel > 0:
                self.extrels = self._parse_relocs(extreloff, nextrel)
            if nlocrel > 0:
                self.locrels = self._parse_relocs(locreloff, nlocrel)

        self.by_name: dict[str, int] = {}
        self.by_addr: dict[int, list[str]] = {}
        for sym in self.syms:
            if sym.is_defined and sym.name:
                self.by_name.setdefault(sym.name, sym.nvalue)
                self.by_addr.setdefault(sym.nvalue, []).append(sym.name)

    def _parse_relocs(self, offset: int, count: int) -> list[RelocEntry]:
        out: list[RelocEntry] = []
        for i in range(count):
            r_addr, r_info = struct.unpack_from("<iI", self.data, offset + i * 8)
            out.append(
                RelocEntry(
                    address=r_addr,
                    symbolnum=r_info & 0x00FFFFFF,
                    pcrel=bool((r_info >> 24) & 1),
                    length=(r_info >> 25) & 3,
                    extern=bool((r_info >> 27) & 1),
                    rtype=(r_info >> 28) & 0xF,
                )
            )
        return out

    def file_offset(self, va: int, length: int = 8) -> int | None:
        for seg in self.segments:
            if seg.vmaddr <= va and (va - seg.vmaddr) + length <= seg.filesize:
                return seg.fileoff + (va - seg.vmaddr)
        return None

    def u64(self, va: int) -> int:
        off = self.file_offset(va, 8)
        if off is None:
            raise KeyError(f"VA 0x{va:x} is not backed by file bytes")
        return struct.unpack_from("<Q", self.data, off)[0]

    def text_bounds(self) -> tuple[int, int]:
        lo: int | None = None
        hi: int = 0
        for seg in self.segments:
            if seg.name in ("__TEXT", "__TEXT_EXEC") and seg.vmsize > 0:
                s_lo = seg.vmaddr
                s_hi = seg.vmaddr + seg.vmsize
                lo = s_lo if lo is None else min(lo, s_lo)
                hi = max(hi, s_hi)
        if lo is None:
            raise ValueError(f"{self.path}: no __TEXT segment")
        return (lo, hi)

    def default_reloc_base(self) -> int:
        for seg in self.segments:
            if seg.name != "__PAGEZERO":
                return seg.vmaddr
        return 0

    def build_reloc_maps(
        self, base: int | None = None
    ) -> tuple[dict[int, tuple[str, int]], set[int]]:
        """Return (ext_relocs: va -> (sym_name, addend), loc_relocs: set of va)."""
        if base is None:
            base = self.default_reloc_base()
        ext_map: dict[int, tuple[str, int]] = {}
        loc_set: set[int] = set()

        if self.extrels or self.locrels:
            for r in self.extrels:
                if r.pcrel:
                    continue
                va = base + r.address
                sym_name = self.syms[r.symbolnum].name if r.symbolnum < len(self.syms) else ""
                addend = self.u64(va) if r.length == 3 and self.file_offset(va, 8) is not None else 0
                ext_map[va] = (sym_name, addend)
            for r in self.locrels:
                if r.pcrel:
                    continue
                loc_set.add(base + r.address)
        else:
            for s_addr, r in self.sect_relocs:
                if r.pcrel:
                    continue
                va = s_addr + r.address
                if r.extern:
                    sym_name = self.syms[r.symbolnum].name if r.symbolnum < len(self.syms) else ""
                    addend = self.u64(va) if r.length == 3 and self.file_offset(va, 8) is not None else 0
                    ext_map[va] = (sym_name, addend)
                else:
                    loc_set.add(va)

        return ext_map, loc_set

    def name_at(self, va: int) -> str | None:
        names = self.by_addr.get(va)
        return names[0] if names else None

    def undef_syms(self) -> list[str]:
        return sorted({sym.name for sym in self.syms if sym.is_undef and sym.name})
