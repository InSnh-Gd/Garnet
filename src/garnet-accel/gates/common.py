# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
"""Shared path resolution and vtable override helpers for GarnetAccel gates."""

from __future__ import annotations

import json
import os
from pathlib import Path

from leaves import (  # noqa: F401
    EXPECT_CLASSES,
    FB_EXTRA,
    FB_LEAF,
    FB_PURE,
    HAND,
    LEAVES,
    NEGATIVE_CLASS,
    OSDEFINE_SLOTS,
    TRAMP,
    expected_slots,
)

HERE: str = str(Path(__file__).resolve().parent)
LAYOUT: str = str(Path(HERE).parents[2] / "tools" / "ioaccel-layout")
LAYOUT_OUT: str = os.path.abspath(
    os.path.expanduser(
        os.environ.get("GARNET_LAYOUT_OUT", "").strip()
        or os.path.join(LAYOUT, "layout-out")
    )
)


def model() -> dict:
    """Return model.json['classes'] from the active layout output directory."""
    with open(os.path.join(LAYOUT_OUT, "model.json"), "r", encoding="utf-8") as fh:
        return json.load(fh)["classes"]


def forwarded() -> dict:
    """Return forwarded.json from the active layout output directory."""
    with open(os.path.join(LAYOUT_OUT, "forwarded.json"), "r", encoding="utf-8") as fh:
        return json.load(fh)


def ztv(name: str) -> str:
    """Return Mach-O Itanium vtable symbol name (__ZTV<len><name>)."""
    return f"__ZTV{len(name)}{name}"


def override_slots(
    leaf: str,
    parent: str,
    extra: list[int],
    classes_map: dict,
    fwd_map: dict,
) -> list[int]:
    """Compute sorted union of every vtable slot overridden by leaf."""
    slots: set[int] = set(OSDEFINE_SLOTS)
    for row in classes_map[parent]["rows"]:
        if row.get("pure"):
            slots.add(int(row["i"]))
    slots.update(int(x) for x in fwd_map.get(parent, []))
    slots.update(int(x) for x in extra)
    if leaf in TRAMP:
        slots.update(int(x) for x in TRAMP[leaf][1].keys())
    return sorted(slots)
