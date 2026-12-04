#!/usr/bin/env python3
"""Self-test for tools/rdna4/check-objc-selectors.py."""

from __future__ import annotations

import importlib.util
import subprocess
import sys
import tempfile
from pathlib import Path

TOOL_PATH = Path(__file__).resolve().parent.parent / "check-objc-selectors.py"
REPO_ROOT = TOOL_PATH.parent.parent.parent

spec = importlib.util.spec_from_file_location("check_objc_selectors", TOOL_PATH)
assert spec and spec.loader
checker = importlib.util.module_from_spec(spec)
sys.modules["check_objc_selectors"] = checker
spec.loader.exec_module(checker)


def write_tree(root: Path, files: dict[str, str]) -> list[Path]:
    paths: list[Path] = []
    for rel, content in files.items():
        p = root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content, encoding="utf-8")
        paths.append(p)
    return paths


def test_valid_sources_pass() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        paths = write_tree(
            root,
            {
                "enc.h": """
@interface Foo : NSObject
@property (nonatomic, readonly) int rdna4Flag;
- (void *)rdna4EnsureScratch;
- (void)rdna4EncodeFX:(id)fx count:(int)n;
- (id)icbPipelineForTopology:(int)t cull:(int)c;
@end
""",
                "enc.m": """
@implementation Foo {
    int _x;
}
- (void *)rdna4EnsureScratch GM_OBJC_DIRECT { return 0; }
- (void)rdna4EncodeFX:(id)fx count:(int)n { (void)fx; (void)n; }
@end

@implementation Foo (Category)
- (id)icbPipelineForTopology:(int)t cull:(int)c { return nil; }
@end

static void caller(Foo *f, int arr[4], int rdna4Index, int cond) {
    // [f rdna4CommentOnly]
    /* [f rdna4BlockComment:1] */
    const char *s = "[f rdna4InString]";
    int v = arr[rdna4Index];
    (void)s; (void)v;
    void *sc = [f rdna4EnsureScratch];
    int flag = [f rdna4Flag];
    [f rdna4EncodeFX:(cond ? f : nil) count:(cond ? 1 : 2)];
    id p = [(Foo *)f icbPipelineForTopology:0 cull:1];
    if ([f respondsToSelector:@selector(rdna4OptionalHook)]) {
        [f rdna4OptionalHook];
    }
    (void)sc; (void)flag; (void)p;
}
""",
            },
        )
        res = checker.scan_files(paths)
        assert not res.missing, f"expected no missing selectors, got: {res.missing}"
        res_strict = checker.scan_files(paths, include_guarded=True)
        missing_strict = {m.selector for m in res_strict.missing}
        assert missing_strict == {"rdna4OptionalHook"}, f"expected guarded miss, got: {missing_strict}"


def test_catches_deleted_selectors() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        paths = write_tree(
            root,
            {
                "broken.h": """
@interface Bar : NSObject
- (void *)rdna4EnsureScratch;
- (id)rdna4BaseDescriptor;
- (void)rdna4EncodeFX:(id)fx count:(int)n fence:(id)f;
@end
""",
                "broken.m": """
@implementation Bar
- (id)rdna4Present { return self; }
@end

static void use_bar(Bar *b) {
    void *sc = [[b rdna4Present] rdna4EnsureScratch];
    id desc = [b rdna4BaseDescriptor];
    [b rdna4EncodeFX:desc count:1 fence:nil];
    SEL bad = @selector(gmMissingHelper:);
    (void)sc; (void)bad;
}
""",
            },
        )
        res = checker.scan_files(paths)
        got = {m.selector for m in res.missing}
        expected = {
            "rdna4EnsureScratch",
            "rdna4BaseDescriptor",
            "rdna4EncodeFX:count:fence:",
            "gmMissingHelper:",
        }
        assert got == expected, f"expected {expected}, got {got}"

        proc = subprocess.run(
            [sys.executable, str(TOOL_PATH), str(root)],
            capture_output=True,
            text=True,
            check=False,
        )
        assert proc.returncode == 1, f"CLI should exit 1 on missing selectors, got {proc.returncode}"
        for sel in expected:
            assert sel in proc.stderr, f"CLI stderr missing {sel}: {proc.stderr}"


def test_encoder_files_have_no_undefined_internal_calls() -> None:
    metal_dir = REPO_ROOT / "src/garnet-metal"
    all_files = checker.collect_target_files([metal_dir])
    res = checker.scan_files(all_files)
    enc_missing = [
        m
        for m in res.missing
        if Path(m.path).name in ("garnet_render_encoder.m", "garnet_compute_blit_encoder.m")
    ]
    assert not enc_missing, f"encoder files call undefined internal selectors: {enc_missing}"
    assert "rdna4EnsureScratch" in res.defined, "rdna4EnsureScratch must be implemented"
    assert "rdna4SnapshotResources" in res.defined, "rdna4SnapshotResources must be implemented"


def main() -> int:
    test_valid_sources_pass()
    test_catches_deleted_selectors()
    test_encoder_files_have_no_undefined_internal_calls()
    print("check-objc-selectors-test: PASS (3/3)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
