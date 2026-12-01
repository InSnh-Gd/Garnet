"""Environment bindings, x86_64 Mach-O image reader, and Itanium C++ demangler."""

from __future__ import annotations

import bisect
import mmap
import os
import shutil
import struct
import subprocess
import sys
from typing import Sequence

KERNEL_BASE: int = 0xFFFFFF8000100000

_MH_MAGIC_64 = 0xFEEDFACF
_LC_SEGMENT_64 = 0x19
_DEFINED_NM_TYPES = frozenset({"S", "T", "t", "D", "d", "s", "b", "B"})


def _require_env(var_name: str) -> str:
    value = os.environ.get(var_name, "").strip()
    if not value:
        sys.exit(f"error: {var_name} must be set and non-empty")
    return os.path.expanduser(value)


def _resolve_cxxfilt() -> str:
    override = os.environ.get("GARNET_CXXFILT", "").strip()
    if override:
        return override
    for candidate in ("llvm-cxxfilt", "c++filt"):
        found = shutil.which(candidate)
        if found:
            return found
    return "c++filt"


WORK: str = _require_env("GARNET_KC_WORK")
OUT: str = os.path.abspath(
    os.path.expanduser(os.environ.get("GARNET_LAYOUT_OUT", "").strip() or "layout-out")
)
KEXTDIR: str = os.path.join(WORK, "kexts")
BOOT_KC: str = os.path.join(WORK, "kc", "BootKernelExtensions.kc")
SYS_KC: str = os.path.join(WORK, "kc", "SystemKernelExtensions.kc")
FAMILY: str = os.path.join(KEXTDIR, "com.apple.iokit.IOAcceleratorFamily2")
PARAVIRT: str = os.path.join(KEXTDIR, "com.apple.driver.AppleParavirtGPU")
NM: str = os.environ.get("GARNET_NM", "").strip() or "nm"
CXXFILT: str = _resolve_cxxfilt()


def demangle(names: Sequence[str]) -> list[str]:
    """Demangle Mach-O Itanium C++ symbols in one batch invocation."""
    if not names:
        return []
    payload = "\n".join(names) + "\n"
    result = subprocess.run(
        [CXXFILT, "-_"],
        input=payload,
        text=True,
        capture_output=True,
        check=True,
    )
    return result.stdout.splitlines()


def _parse_segments(buf: mmap.mmap | bytes) -> list[tuple[int, int, int, str]]:
    size = len(buf)
    if size < 32:
        raise ValueError("Mach-O file truncated before mach_header_64")
    magic, _, _, _, ncmds, sizeofcmds, _, _ = struct.unpack_from("<8I", buf, 0)
    if magic != _MH_MAGIC_64:
        raise ValueError(f"unsupported Mach-O magic 0x{magic:08x}")
    cmd_end = 32 + sizeofcmds
    if cmd_end > size:
        raise ValueError("Mach-O load commands exceed file size")

    segs: list[tuple[int, int, int, str]] = []
    pos = 32
    for _ in range(ncmds):
        if pos + 8 > cmd_end:
            raise ValueError("truncated load command header")
        cmd, cmdsize = struct.unpack_from("<II", buf, pos)
        if cmdsize < 8 or pos + cmdsize > cmd_end:
            raise ValueError("invalid load command size")
        if cmd == _LC_SEGMENT_64:
            if cmdsize < 72:
                raise ValueError("truncated LC_SEGMENT_64 command")
            raw_name = bytes(buf[pos + 8 : pos + 24])
            segname = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="replace")
            vmaddr, _, fileoff, filesize = struct.unpack_from("<4Q", buf, pos + 24)
            if fileoff > size or filesize > size - fileoff:
                raise ValueError(f"segment {segname!r} extends past end of file")
            segs.append((vmaddr, filesize, fileoff, segname))
        pos += cmdsize
    return segs


def _load_nm_symbols(path: str, va_bias: int) -> list[tuple[int, str]]:
    proc = subprocess.run(
        [NM, "-n", path],
        text=True,
        capture_output=True,
        check=True,
    )
    entries: list[tuple[int, str]] = []
    for line in proc.stdout.splitlines():
        if not line or line[0] in (" ", "\t"):
            continue
        parts = line.split(None, 2)
        if len(parts) != 3:
            continue
        addr_hex, sym_type, sym_name = parts
        if not addr_hex or sym_type not in _DEFINED_NM_TYPES:
            continue
        entries.append((int(addr_hex, 16) - va_bias, sym_name))
    entries.sort(key=lambda item: (item[0], item[1]))
    return entries


class Image:
    """Read-only view of an x86_64 Mach-O image's segments and defined symbols."""

    def __init__(self, path: str, name: str | None = None, va_bias: int = 0) -> None:
        self.path: str = path
        self.name: str = name if name is not None else os.path.basename(path)
        self.bias: int = va_bias

        with open(path, "rb") as fh:
            if fh.seek(0, os.SEEK_END) < 32:
                raise ValueError(f"Mach-O image too small: {path}")
            self._buf: mmap.mmap = mmap.mmap(fh.fileno(), 0, access=mmap.ACCESS_READ)

        self.segs: list[tuple[int, int, int, str]] = _parse_segments(self._buf)
        self.syms: list[tuple[int, str]] = _load_nm_symbols(path, va_bias)
        self.addrs: list[int] = [addr for addr, _ in self.syms]
        self.by_name: dict[str, int] = {sym: addr for addr, sym in self.syms}

    def _file_offset(self, va: int, length: int) -> int | None:
        if length < 0:
            return None
        addr = va + self.bias
        for vmaddr, filesize, fileoff, _ in self.segs:
            if vmaddr <= addr and (addr - vmaddr) <= filesize - length:
                return fileoff + (addr - vmaddr)
        return None

    def rd64(self, va: int) -> int | None:
        off = self._file_offset(va, 8)
        if off is None:
            return None
        return struct.unpack_from("<Q", self._buf, off)[0]

    def rdbytes(self, va: int, n: int) -> bytes | None:
        off = self._file_offset(va, n)
        if off is None:
            return None
        return bytes(self._buf[off : off + n])

    def cstr(self, va: int) -> str | None:
        addr = va + self.bias
        for vmaddr, filesize, fileoff, _ in self.segs:
            if vmaddr <= addr < vmaddr + filesize:
                avail = min(128, (vmaddr + filesize) - addr)
                off = fileoff + (addr - vmaddr)
                raw = bytes(self._buf[off : off + avail]).split(b"\x00", 1)[0]
                try:
                    return raw.decode("utf-8")
                except UnicodeDecodeError:
                    return None
        return None

    def sym_at(self, va: int) -> tuple[int, str] | None:
        idx = bisect.bisect_right(self.addrs, va) - 1
        if idx < 0:
            return None
        return self.syms[idx]

    def sym_exact(self, va: int) -> str | None:
        hit = self.sym_at(va)
        if hit is None or hit[0] != va:
            return None
        return hit[1]

    def aliases_at(self, va: int) -> list[str]:
        lo = bisect.bisect_left(self.addrs, va)
        hi = bisect.bisect_right(self.addrs, va)
        return [self.syms[i][1] for i in range(lo, hi)]

    def vtable_end(self, name: str) -> int:
        start = self.by_name[name]
        idx = bisect.bisect_right(self.addrs, start)
        if idx < len(self.addrs):
            return self.addrs[idx]
        return start + 0x2000
