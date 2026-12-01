"""Memoized exported-symbol index across IOAcceleratorFamily2, Boot KC, and System KC."""

from __future__ import annotations

import subprocess
from typing import Iterable

import kcmod

_CACHE: dict[str, str] | None = None


def load() -> dict[str, str]:
    """Return every globally exported defined symbol mapped to its first-seen image tag."""
    global _CACHE
    if _CACHE is not None:
        return _CACHE

    table: dict[str, str] = {}
    sources = (
        (kcmod.FAMILY, "family"),
        (kcmod.BOOT_KC, "boot"),
        (kcmod.SYS_KC, "system"),
    )
    for path, tag in sources:
        proc = subprocess.run(
            [kcmod.NM, "-gU", path],
            text=True,
            capture_output=True,
            check=True,
        )
        for line in proc.stdout.splitlines():
            parts = line.split(None, 2)
            if len(parts) == 3:
                table.setdefault(parts[2], tag)

    _CACHE = table
    return table


def exported_name(mangled_list: Iterable[str]) -> str | None:
    """Return the first symbol from mangled_list present in the exported symbol table."""
    table = load()
    for sym in mangled_list:
        if sym in table:
            return sym
    return None
