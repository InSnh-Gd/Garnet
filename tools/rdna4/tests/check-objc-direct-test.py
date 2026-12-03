#!/usr/bin/env python3
"""Unit tests for tools/rdna4/check-objc-direct.py (positive + negative cases)."""
from __future__ import annotations

import pathlib
import subprocess
import sys
import tempfile


REPO = pathlib.Path(__file__).resolve().parents[3]
CHECKER = REPO / "tools/rdna4/check-objc-direct.py"
METAL_DIR = REPO / "src/garnet-metal"


def run_checker(target: pathlib.Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(CHECKER), str(target)],
        capture_output=True,
        text=True,
        check=False,
    )


def main() -> int:
    # 1. Production src/garnet-metal must pass with zero violations.
    prod = run_checker(METAL_DIR)
    assert prod.returncode == 0, f"production tree failed: {prod.stdout}\n{prod.stderr}"
    assert "PASS" in prod.stdout, prod.stdout

    with tempfile.TemporaryDirectory(prefix="garnet-objc-direct-test-") as td:
        base = pathlib.Path(td)

        # 2. Clean synthetic fixture passes.
        clean = base / "clean"
        clean.mkdir()
        (clean / "a.h").write_text(
            "@interface Foo : NSObject\n- (void)rdna4HotHelper:(int)x GM_OBJC_DIRECT;\n@end\n",
            encoding="utf-8",
        )
        (clean / "a.m").write_text(
            "@implementation Foo\n- (void)rdna4HotHelper:(int)x { (void)x; }\n@end\n",
            encoding="utf-8",
        )
        res = run_checker(clean)
        assert res.returncode == 0, res.stderr

        # 3. Negative test: fake @selector collision MUST fail closed.
        sel_bad = base / "sel-collision"
        sel_bad.mkdir()
        (sel_bad / "a.h").write_text(
            "@interface Foo : NSObject\n- (void)rdna4FakeHot:(int)x GM_OBJC_DIRECT;\n@end\n",
            encoding="utf-8",
        )
        (sel_bad / "b.m").write_text(
            "SEL s = @selector(rdna4FakeHot:);\n",
            encoding="utf-8",
        )
        res = run_checker(sel_bad)
        assert res.returncode != 0, "expected @selector collision to fail"
        assert "rdna4FakeHot:" in res.stderr, res.stderr

        # 4. Negative test: sel_registerName collision with raw objc_direct MUST fail closed.
        reg_bad = base / "sel-register-collision"
        reg_bad.mkdir()
        (reg_bad / "a.h").write_text(
            "@interface Foo : NSObject\n- (int)rdna4Dyn __attribute__((objc_direct));\n@end\n",
            encoding="utf-8",
        )
        (reg_bad / "b.m").write_text(
            'SEL s = sel_registerName("rdna4Dyn");\n',
            encoding="utf-8",
        )
        res = run_checker(reg_bad)
        assert res.returncode != 0, "expected sel_registerName collision to fail"
        assert "rdna4Dyn" in res.stderr, res.stderr

        # 5. Negative test: @protocol selector collision MUST fail closed.
        proto_bad = base / "proto-collision"
        proto_bad.mkdir()
        (proto_bad / "p.h").write_text(
            "@protocol BarProto\n- (void)rdna4ProtoMethod;\n@end\n"
            "@interface Bar : NSObject <BarProto>\n- (void)rdna4ProtoMethod GM_OBJC_DIRECT;\n@end\n",
            encoding="utf-8",
        )
        res = run_checker(proto_bad)
        assert res.returncode != 0, "expected @protocol collision to fail"
        assert "rdna4ProtoMethod" in res.stderr, res.stderr

    print("check-objc-direct-test: PASS (5 cases)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
