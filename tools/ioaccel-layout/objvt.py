"""Unlinked x86_64 MH_OBJECT section, symbol-table, relocation, and vtable reader."""

from __future__ import annotations

import struct

_MH_MAGIC_64 = 0xFEEDFACF
_MH_OBJECT = 1
_LC_SYMTAB = 0x02
_LC_SEGMENT_64 = 0x19
_N_TYPE_MASK = 0x0E
_N_SECT = 0x0E


def parse(path: str) -> tuple[bytes, list[dict], list[dict]]:
    """Parse an x86_64 MH_OBJECT file into (raw_bytes, sections, symbols)."""
    with open(path, "rb") as fh:
        raw = fh.read()

    total = len(raw)
    if total < 32:
        raise ValueError(f"Mach-O object truncated: {path}")

    magic, _, _, filetype, ncmds, sizeofcmds, _, _ = struct.unpack_from("<8I", raw, 0)
    if magic != _MH_MAGIC_64:
        raise ValueError(f"not a 64-bit Mach-O file (magic=0x{magic:08x}): {path}")
    if filetype != _MH_OBJECT:
        raise ValueError(f"expected MH_OBJECT (1), got filetype={filetype}: {path}")

    cmd_end = 32 + sizeofcmds
    if cmd_end > total:
        raise ValueError(f"load commands exceed file size: {path}")

    sections: list[dict] = []
    symbols: list[dict] = []
    pos = 32

    for _ in range(ncmds):
        if pos + 8 > cmd_end:
            raise ValueError("truncated load command header")
        cmd, cmdsize = struct.unpack_from("<II", raw, pos)
        if cmdsize < 8 or pos + cmdsize > cmd_end:
            raise ValueError("invalid load command size")

        if cmd == _LC_SEGMENT_64:
            if cmdsize < 72:
                raise ValueError("truncated LC_SEGMENT_64 command")
            nsects = struct.unpack_from("<I", raw, pos + 64)[0]
            if 72 + 80 * nsects > cmdsize:
                raise ValueError("section array exceeds LC_SEGMENT_64 size")
            for idx in range(nsects):
                soff = pos + 72 + 80 * idx
                sectname = raw[soff : soff + 16].split(b"\x00", 1)[0].decode(
                    "ascii", errors="replace"
                )
                segname = raw[soff + 16 : soff + 32].split(b"\x00", 1)[0].decode(
                    "ascii", errors="replace"
                )
                addr, size, offset, align, reloff, nreloc = struct.unpack_from(
                    "<QQIIII", raw, soff + 32
                )
                if offset and size and offset + size > total:
                    raise ValueError(f"section {segname},{sectname} out of bounds")
                if nreloc and reloff + 8 * nreloc > total:
                    raise ValueError(f"relocations for {segname},{sectname} out of bounds")

                relocs: list[tuple[int, int, int, int]] = []
                for r_idx in range(nreloc):
                    r_addr, r_info = struct.unpack_from("<iI", raw, reloff + 8 * r_idx)
                    r_symnum = r_info & 0xFFFFFF
                    r_extern = (r_info >> 27) & 1
                    r_type = (r_info >> 28) & 0xF
                    relocs.append((r_addr, r_symnum, r_extern, r_type))

                sections.append(
                    {
                        "sectname": sectname,
                        "segname": segname,
                        "addr": addr,
                        "size": size,
                        "offset": offset,
                        "align": align,
                        "reloff": reloff,
                        "nreloc": nreloc,
                        "relocs": relocs,
                    }
                )
        elif cmd == _LC_SYMTAB:
            if cmdsize < 24:
                raise ValueError("truncated LC_SYMTAB command")
            symoff, nsyms, stroff, strsize = struct.unpack_from("<4I", raw, pos + 8)
            if symoff + 16 * nsyms > total or stroff + strsize > total:
                raise ValueError("symbol or string table out of bounds")
            strtab_end = stroff + strsize
            for s_idx in range(nsyms):
                n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from(
                    "<IBBHQ", raw, symoff + 16 * s_idx
                )
                if n_strx < strsize:
                    name_bytes = raw[stroff + n_strx : strtab_end].split(b"\x00", 1)[0]
                    name = name_bytes.decode("utf-8", errors="replace")
                else:
                    name = ""
                symbols.append(
                    {
                        "name": name,
                        "type": n_type,
                        "sect": n_sect,
                        "desc": n_desc,
                        "value": n_value,
                    }
                )

        pos += cmdsize

    return (raw, sections, symbols)


def vtable(path: str, vtsym: str) -> list[dict[str, str]] | None:
    """Extract ordered slot descriptors for vtsym from an x86_64 MH_OBJECT file."""
    raw, sections, symbols = parse(path)
    target = next(
        (
            sym
            for sym in symbols
            if sym["name"] == vtsym and (sym["type"] & _N_TYPE_MASK) == _N_SECT
        ),
        None,
    )
    if target is None:
        return None

    sect_idx = target["sect"]
    if sect_idx < 1 or sect_idx > len(sections):
        raise ValueError(f"invalid section index {sect_idx} for {vtsym}")
    sec = sections[sect_idx - 1]

    sec_end = sec["addr"] + sec["size"]
    next_addrs = [
        sym["value"]
        for sym in symbols
        if (sym["type"] & _N_TYPE_MASK) == _N_SECT
        and sym["sect"] == sect_idx
        and sym["value"] > target["value"]
    ]
    end = min(min(next_addrs), sec_end) if next_addrs else sec_end

    base_off = target["value"] - sec["addr"]
    nslots = (end - target["value"] - 16) // 8
    if nslots < 0:
        raise ValueError(f"vtable {vtsym} shorter than 16-byte Itanium prefix")

    rel_map: dict[int, tuple[int, int, int]] = {
        r_addr: (r_symnum, r_extern, r_type)
        for r_addr, r_symnum, r_extern, r_type in sec["relocs"]
    }

    def_by_addr: dict[int, str] = {}
    for sym in symbols:
        if (sym["type"] & _N_TYPE_MASK) == _N_SECT:
            def_by_addr.setdefault(sym["value"], sym["name"])

    slots: list[dict[str, str]] = []
    for i in range(nslots):
        slot_off = base_off + 16 + 8 * i
        file_off = sec["offset"] + slot_off
        if file_off < 0 or file_off + 8 > len(raw):
            raise ValueError(f"vtable slot {vtsym}[{i}] out of file bounds")
        val = struct.unpack_from("<Q", raw, file_off)[0]
        rel = rel_map.get(slot_off)

        if rel is not None and rel[1] == 1:
            sym_idx = rel[0]
            if sym_idx >= len(symbols):
                raise ValueError(f"relocation symbol index {sym_idx} out of range")
            sym = symbols[sym_idx]
            kind = "def" if (sym["type"] & _N_TYPE_MASK) == _N_SECT else "ref"
            slots.append({"kind": kind, "sym": sym["name"]})
        elif rel is not None or val != 0:
            sym_name = def_by_addr.get(val, f"<local 0x{val:x}>")
            slots.append({"kind": "def", "sym": sym_name})
        else:
            slots.append({"kind": "null", "sym": ""})

    return slots
