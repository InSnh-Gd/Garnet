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
    # 1. Production src/garnet-metal (including tests/) must pass with zero violations.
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

        # 6. Negative test: direct method implemented on >1 class (subclass override or mock) MUST fail closed.
        multi_bad = base / "multi-class-collision"
        (multi_bad / "tests").mkdir(parents=True)
        (multi_bad / "a.h").write_text(
            "@interface Cmd : NSObject\n- (BOOL)rdna4Upload:(const void *)p\n    length:(int)n GM_OBJC_DIRECT;\n@end\n",
            encoding="utf-8",
        )
        (multi_bad / "tests/mock.m").write_text(
            "@implementation MockCmd\n- (BOOL)rdna4Upload:(const void *)p\n    length:(int)n { return YES; }\n@end\n",
            encoding="utf-8",
        )
        res = run_checker(multi_bad)
        assert res.returncode != 0, "expected multi-class direct collision to fail"
        assert "MockCmd" in res.stderr and "rdna4Upload:length:" in res.stderr, res.stderr

        # 7. Negative test: direct method called on NSArray subscript receiver MUST fail closed.
        sub_bad = base / "subscript-receiver"
        sub_bad.mkdir()
        (sub_bad / "a.h").write_text(
            "@interface Smp : NSObject\n- (BOOL)rdna4PixCoord GM_OBJC_DIRECT;\n@end\n",
            encoding="utf-8",
        )
        (sub_bad / "b.m").write_text(
            "BOOL v = [row[1] rdna4PixCoord];\n",
            encoding="utf-8",
        )
        res = run_checker(sub_bad)
        assert res.returncode != 0, "expected subscript/id receiver to fail"
        assert "rdna4PixCoord" in res.stderr and "subscript" in res.stderr, res.stderr

        # 8. Negative test: direct method called on explicit (id) receiver MUST fail closed.
        id_bad = base / "id-cast-receiver"
        id_bad.mkdir()
        (id_bad / "a.h").write_text(
            "@interface Smp : NSObject\n- (void)rdna4FastPin:(int)x GM_OBJC_DIRECT;\n@end\n",
            encoding="utf-8",
        )
        (id_bad / "b.m").write_text(
            "[(id)obj rdna4FastPin:1];\n",
            encoding="utf-8",
        )
        res = run_checker(id_bad)
        assert res.returncode != 0, "expected (id) receiver to fail"
        assert "rdna4FastPin:" in res.stderr and "(id)" in res.stderr, res.stderr

        # 9. Negative test: mixed direct + non-direct @interface declaration on same class MUST fail closed.
        mix_bad = base / "mixed-same-class-decl"
        mix_bad.mkdir()
        (mix_bad / "a.h").write_text(
            "@interface Pso : NSObject\n- (BOOL)rdna4IsCacheable GM_OBJC_DIRECT;\n@end\n",
            encoding="utf-8",
        )
        (mix_bad / "a.m").write_text(
            "@interface Pso (CacheCat)\n- (BOOL)rdna4IsCacheable;\n@end\n"
            "@implementation Pso\n- (BOOL)rdna4IsCacheable { return YES; }\n@end\n",
            encoding="utf-8",
        )
        res = run_checker(mix_bad)
        assert res.returncode != 0, "expected mixed direct/non-direct same-class @interface to fail"
        assert "rdna4IsCacheable" in res.stderr and "non-direct @interface" in res.stderr, res.stderr

        # 10. Negative test: direct method declared in named category but implemented in primary @implementation MUST fail closed.
        cat_to_prim = base / "category-decl-primary-impl"
        cat_to_prim.mkdir()
        (cat_to_prim / "a.h").write_text(
            "@interface Enc : NSObject\n@end\n"
            "@interface Enc (Internal)\n- (void *)rdna4Dest:(int)i GM_OBJC_DIRECT;\n@end\n",
            encoding="utf-8",
        )
        (cat_to_prim / "a.m").write_text(
            "@implementation Enc\n- (void *)rdna4Dest:(int)i { (void)i; return 0; }\n@end\n",
            encoding="utf-8",
        )
        res = run_checker(cat_to_prim)
        assert res.returncode != 0, "expected category-declared / primary-implemented direct method to fail"
        assert "rdna4Dest:" in res.stderr and "container mismatch" in res.stderr, res.stderr

        # 11. Negative test: direct method declared in primary @interface but implemented in named category @implementation MUST fail closed.
        prim_to_cat = base / "primary-decl-category-impl"
        prim_to_cat.mkdir()
        (prim_to_cat / "a.h").write_text(
            "@interface Enc : NSObject\n- (void)rdna4Bind:(int)i GM_OBJC_DIRECT;\n@end\n",
            encoding="utf-8",
        )
        (prim_to_cat / "a.m").write_text(
            "@implementation Enc (Bindings)\n- (void)rdna4Bind:(int)i { (void)i; }\n@end\n",
            encoding="utf-8",
        )
        res = run_checker(prim_to_cat)
        assert res.returncode != 0, "expected primary-declared / category-implemented direct method to fail"
        assert "rdna4Bind:" in res.stderr and "container mismatch" in res.stderr, res.stderr

        # 12. Positive test: matching named category @interface + @implementation, and anonymous class extension () + primary @implementation MUST pass.
        cat_ok = base / "matching-containers-ok"
        cat_ok.mkdir()
        (cat_ok / "a.h").write_text(
            "@interface Cmd : NSObject\n@end\n"
            "@interface Cmd (ArgCommands)\n- (void)rdna4CopyArgs GM_OBJC_DIRECT;\n@end\n",
            encoding="utf-8",
        )
        (cat_ok / "a.m").write_text(
            "@interface Cmd ()\n- (void)rdna4ExtHelper GM_OBJC_DIRECT;\n@end\n"
            "@implementation Cmd\n- (void)rdna4ExtHelper {}\n@end\n"
            "@implementation Cmd (ArgCommands)\n- (void)rdna4CopyArgs {}\n@end\n",
            encoding="utf-8",
        )
        res = run_checker(cat_ok)
        assert res.returncode == 0, f"expected matching category + class-extension containers to pass: {res.stderr}"

    print("check-objc-direct-test: PASS (12 cases)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
