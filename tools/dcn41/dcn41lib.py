# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet contributors
"""Shared paths, memory/timeout guards, and subprocess helpers for tools/dcn41."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
TOOLS = HERE.parent
ROOT = TOOLS.parent
SRC = ROOT / "src" / "dcn41"

AMD = ROOT / "re" / "linux-dc" / "drivers" / "gpu" / "drm" / "amd"
DISPLAY = AMD / "display"
DC = DISPLAY / "dc"
ASIC_DCN = AMD / "include" / "asic_reg" / "dcn"
OFFSET_H = ASIC_DCN / "dcn_4_1_0_offset.h"
SHMASK_H = ASIC_DCN / "dcn_4_1_0_sh_mask.h"

_build_env = os.environ.get("DCN41_BUILD", "").strip()
if _build_env:
    BUILD = Path(_build_env)
else:
    BUILD = Path(os.environ.get("TMPDIR") or tempfile.gettempdir()) / "dcn41-build"

LINUX_COMMIT = "238650ef6c7c"

_cc_env = os.environ.get("CC", "").strip()
if _cc_env and Path(_cc_env).name not in ("gcc", "cc"):
    CLANG = _cc_env
else:
    CLANG = shutil.which("clang") or "/usr/bin/clang"


class GuardKilled(RuntimeError):
    """Raised when a memory or wall-clock guard aborts a subprocess."""

    def __init__(self, message, kind="guard", seconds=0.0, cmd=None):
        super().__init__(message)
        self.kind = kind
        self.seconds = float(seconds)
        self.cmd = cmd


def require_memory(what):
    """Verify sufficient free memory before launching compilers or test runs."""
    if sys.platform.startswith("linux"):
        mem_total_kb = 0
        mem_avail_kb = 0
        with open("/proc/meminfo", "r", encoding="utf-8") as fh:
            for line in fh:
                if line.startswith("MemTotal:"):
                    mem_total_kb = int(line.split()[1])
                elif line.startswith("MemAvailable:"):
                    mem_avail_kb = int(line.split()[1])
        if mem_avail_kb < 512 * 1024:
            raise GuardKilled(
                f"{what}: MemAvailable {mem_avail_kb // 1024} MiB < 512 MiB",
                kind="memory",
                seconds=0.0,
                cmd=what,
            )
        return (100.0 * mem_avail_kb / mem_total_kb) if mem_total_kb > 0 else 100.0

    if sys.platform == "darwin":
        proc = subprocess.run(
            ["/usr/bin/memory_pressure", "-Q"],
            capture_output=True,
            text=True,
            check=False,
        )
        match = re.search(r"(\d+)\s*%", proc.stdout + "\n" + proc.stderr)
        if match:
            free_pct = float(match.group(1))
            if free_pct < 40.0:
                raise GuardKilled(
                    f"{what}: macOS free memory {free_pct:.0f}% < 40%",
                    kind="memory",
                    seconds=0.0,
                    cmd=what,
                )
            return free_pct
    return 100.0


def run(cmd, what, log=None, wall_s=90.0, **kw):
    """Run a command under memory and wall-clock guards with optional logging."""
    mem_before = require_memory(what)
    run_kw = {"capture_output": True, "text": True, "check": False}
    run_kw.update(kw)
    try:
        proc = subprocess.run(cmd, timeout=wall_s, **run_kw)
    except subprocess.TimeoutExpired as exc:
        raise GuardKilled(
            f"{what}: exceeded wall timeout of {wall_s}s",
            kind="timeout",
            seconds=wall_s,
            cmd=cmd,
        ) from exc

    proc.mem_free_before = mem_before

    if log is not None:
        log_path = Path(log)
        log_path.parent.mkdir(parents=True, exist_ok=True)
        with open(log_path, "w", encoding="utf-8") as fh:
            fh.write(f"what: {what}\n")
            fh.write(f"cmd: {cmd}\n")
            fh.write(f"mem_free_before_pct: {mem_before:.1f}\n")
            fh.write(f"returncode: {proc.returncode}\n")
            if proc.stdout:
                fh.write("--- stdout ---\n")
                fh.write(proc.stdout)
                if not proc.stdout.endswith("\n"):
                    fh.write("\n")
            if proc.stderr:
                fh.write("--- stderr ---\n")
                fh.write(proc.stderr)
                if not proc.stderr.endswith("\n"):
                    fh.write("\n")
    return proc


def check(proc, what):
    """Abort with diagnostic output tail if subprocess failed."""
    if proc.returncode == 0:
        return proc
    for label, text in (("stdout", proc.stdout), ("stderr", proc.stderr)):
        if text:
            tail = "\n".join(text.splitlines()[-40:])
            sys.stderr.write(f"[{what} {label}]\n{tail}\n")
    raise SystemExit(f"error: {what} failed with exit code {proc.returncode}")


def need_linux():
    """Verify upstream AMD register header tree is present."""
    if not OFFSET_H.is_file():
        raise SystemExit(f"error: missing upstream register header: {OFFSET_H}")
