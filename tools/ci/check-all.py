#!/usr/bin/env python3
"""Unified offline CI check entrypoint for Garnet.

Runs version SSOT validation, public repository hygiene checks, Objective-C
objc_direct contract checks, optional external ABI checks (when Mesa/metal2vulkan
checkouts are provided), YAML syntax checks for .github/**/*.yml, and script
unit tests.
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import sys


REPO_ROOT = Path(__file__).resolve().parents[2]


def run_step(label: str, cmd: list[str], cwd: Path, env: dict[str, str] | None = None) -> None:
    print(f"\n==> {label}")
    proc = subprocess.run(cmd, cwd=str(cwd), env=env)
    if proc.returncode != 0:
        raise RuntimeError(f"step failed ({proc.returncode}): {label}")


def validate_yaml_files(repo_root: Path) -> None:
    github_dir = repo_root / ".github"
    if not github_dir.is_dir():
        print("SKIP: .github directory not found")
        return

    yaml_files = sorted(
        p for p in github_dir.rglob("*")
        if p.is_file() and p.suffix in {".yml", ".yaml"}
    )
    if not yaml_files:
        raise RuntimeError("no .github/**/*.yml files found")

    try:
        import yaml  # type: ignore
    except ImportError:
        yaml = None

    for path in yaml_files:
        rel = path.relative_to(repo_root).as_posix()
        text = path.read_text(encoding="utf-8")
        if not text.strip():
            raise RuntimeError(f"{rel}: empty YAML file")
        for lineno, line in enumerate(text.splitlines(), 1):
            if "\t" in line[: len(line) - len(line.lstrip(" \t"))]:
                raise RuntimeError(f"{rel}:{lineno}: tab character in YAML indentation")

        if yaml is not None:
            doc = yaml.safe_load(text)
            if not isinstance(doc, dict):
                raise RuntimeError(f"{rel}: top-level YAML document must be a mapping")
            if rel.startswith(".github/workflows/"):
                # PyYAML 1.1 parses unquoted `on:` as boolean True.
                has_on = ("on" in doc) or (True in doc)
                if not ("name" in doc and has_on and isinstance(doc.get("jobs"), dict) and doc["jobs"]):
                    raise RuntimeError(f"{rel}: workflow missing required name/on/jobs keys")
            elif rel.startswith(".github/ISSUE_TEMPLATE/") and path.name != "config.yml":
                if not all(k in doc for k in ("name", "description", "body")):
                    raise RuntimeError(f"{rel}: issue form missing required name/description/body keys")
        else:
            # Stdlib structural validation when PyYAML is not installed.
            top_keys = {
                line.split(":", 1)[0].strip()
                for line in text.splitlines()
                if line and not line[0].isspace() and not line.lstrip().startswith("#") and ":" in line
            }
            if rel.startswith(".github/workflows/"):
                for req in ("name", "on", "jobs"):
                    if req not in top_keys:
                        raise RuntimeError(f"{rel}: workflow missing top-level key '{req}'")
            elif rel.startswith(".github/ISSUE_TEMPLATE/") and path.name != "config.yml":
                for req in ("name", "description", "body"):
                    if req not in top_keys:
                        raise RuntimeError(f"{rel}: issue form missing top-level key '{req}'")

    mode = "PyYAML" if yaml is not None else "stdlib structural"
    print(f"yaml-check: PASS ({len(yaml_files)} files verified via {mode})")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--ci-fast",
        action="store_true",
        help="Run fast offline static, hygiene, version SSOT, and script self-tests (default)",
    )
    parser.add_argument(
        "--strict-bundles",
        action="store_true",
        help="Require all tracked bundle Info.plists to match VERSION.json exactly",
    )
    parser.add_argument("--mesa-dir", type=Path, default=None)
    parser.add_argument("--m2v-dir", type=Path, default=None)
    parser.add_argument("--skip-yaml", action="store_true")
    args = parser.parse_args(argv)

    py = sys.executable
    sync_cmd = [py, "tools/build/sync-version.py", "--check"]
    if args.strict_bundles:
        sync_cmd.append("--strict-bundles")

    try:
        run_step("Version SSOT & ABI header check", sync_cmd, REPO_ROOT)
        run_step(
            "Version SSOT unit tests",
            [py, "tools/build/tests/test-sync-version.py"],
            REPO_ROOT,
        )
        run_step(
            "Public repository hygiene scan",
            ["bash", "tools/ci/check-public-hygiene.sh", str(REPO_ROOT)],
            REPO_ROOT,
        )
        run_step(
            "Objective-C objc_direct audit (src/garnet-metal)",
            [py, "tools/rdna4/check-objc-direct.py", "src/garnet-metal"],
            REPO_ROOT,
        )
        run_step(
            "Objective-C objc_direct unit tests",
            [py, "tools/rdna4/tests/check-objc-direct-test.py"],
            REPO_ROOT,
        )

        mesa_dir = args.mesa_dir or (Path(os.environ["GARNET_MESA_SRC"]) if os.getenv("GARNET_MESA_SRC") else None)
        m2v_dir = args.m2v_dir or (Path(os.environ["GARNET_M2V_SRC"]) if os.getenv("GARNET_M2V_SRC") else None)
        if mesa_dir and m2v_dir:
            run_step(
                "External Mesa/metal2vulkan ABI parity check",
                [
                    py,
                    "tools/rdna4/check-dep-abi.py",
                    "--mesa-dir",
                    str(mesa_dir),
                    "--m2v-dir",
                    str(m2v_dir),
                ],
                REPO_ROOT,
            )
            env = os.environ.copy()
            env["GARNET_MESA_SRC"] = str(mesa_dir)
            env["GARNET_M2V_SRC"] = str(m2v_dir)
            run_step(
                "External ABI checker self-tests",
                [py, "tools/rdna4/tests/check-dep-abi-test.py"],
                REPO_ROOT,
                env=env,
            )
        else:
            print(
                "\n==> External Mesa/metal2vulkan ABI parity check\n"
                "SKIP: GARNET_MESA_SRC / GARNET_M2V_SRC not set (run tools/rdna4/fetch-deps.sh to enable)"
            )

        if not args.skip_yaml:
            print("\n==> GitHub YAML syntax check (.github/**/*.yml)")
            validate_yaml_files(REPO_ROOT)

    except RuntimeError as exc:
        print(f"\ncheck-all.py: FAIL: {exc}", file=sys.stderr)
        return 1

    print("\ncheck-all.py: ALL CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
