# IOAcceleratorFamily2 Layout Tools

Tools in this directory inspect local x86_64 macOS Kernel Collections, recover `IOAcceleratorFamily2` and `IOFramebuffer` vtable layouts, generate the C++ declaration header used by GarnetAccel, and verify compiled object vtables against the target kernel collection.

## Local-Only Output Policy

Kernel collection binaries, carved kext images, and everything written to `layout-out/` are derived from local macOS installations. Keep them outside Git; `.gitignore` excludes `layout-out/` and `__pycache__/`. Never commit kernel collections, extracted binaries, `model.json`, TSV dumps, or generated headers.

## Environment Variables

All tools read `GARNET_*` environment variables and fail closed when required inputs are absent:

| Variable | Required By | Purpose |
| --- | --- | --- |
| `GARNET_KC_WORK` | All layout tools | Work directory containing `kc/BootKernelExtensions.kc`, `kc/SystemKernelExtensions.kc`, and carved `kexts/` images |
| `GARNET_LAYOUT_OUT` | All layout tools | Output directory (defaults to `./layout-out`) |
| `GARNET_NM` | `kcmod`, `exports`, `check_layout` | Symbol lister (`nm` by default; pass `llvm-nm` on Linux) |
| `GARNET_CXXFILT` | `kcmod` | Itanium C++ demangler (`llvm-cxxfilt` or `c++filt` by default) |
| `GARNET_MKSDK` | `check_layout` | MacKernelSDK directory containing `Headers/` |
| `GARNET_SDK` | `check_layout` | macOS SDK sysroot (defaults to `xcrun --sdk macosx --show-sdk-path`) |
| `KEXT_CXX` / `CXX` | `check_layout` | C++ compiler binary (`clang++` by default) |

## Workflow

### 1. Carve Kext Images Locally

Create `<GARNET_KC_WORK>/kexts/` from your local `SystemKernelExtensions.kc` so `nm` and segment readers can inspect each member directly while keeping original file offsets and shared `__LINKEDIT` tables intact:

```bash
mkdir -p "$GARNET_KC_WORK/kexts"
python3 tools/ioaccel-layout/extract_fileset.py \
  "$GARNET_KC_WORK/kc/SystemKernelExtensions.kc" \
  com.apple.iokit.IOAcceleratorFamily2 \
  "$GARNET_KC_WORK/kexts/com.apple.iokit.IOAcceleratorFamily2"
python3 tools/ioaccel-layout/extract_fileset.py \
  "$GARNET_KC_WORK/kc/SystemKernelExtensions.kc" \
  com.apple.driver.AppleParavirtGPU \
  "$GARNET_KC_WORK/kexts/com.apple.driver.AppleParavirtGPU"
```

### 2. Dump Vtable Model and Generate Header

```bash
python3 tools/ioaccel-layout/dump_vtables.py
python3 tools/ioaccel-layout/gen_header.py
```

Outputs written to `$GARNET_LAYOUT_OUT`:

- `model.json`: decoded inheritance chains, `OSMetaClass` sizes, and slot tables
- `vtables/<Class>.tsv`: per-class slot tables
- `paravirt_overrides.tsv`: slots introduced or overridden by `AppleParavirtGPU`
- `summary.md`: class inventory and pure-virtual report
- `IOAccelFamily2_decl.h`: C++ class declarations, padding checks, and naked forwarder macros
- `slots.json`, `forwarded.json`, `downgraded.txt`: slot metadata, non-exported forwarder indices, and placeholder downgrade diagnostics

### 3. Verify Layout and Export Fingerprint

Compile minimal test subclasses against `IOAccelFamily2_decl.h` and verify every compiled vtable slot and undefined link reference:

```bash
python3 tools/ioaccel-layout/check_layout.py
```

Useful flags: `--all` checks every emitted class, `--only ClassA,ClassB` restricts the run, `--regen` reruns `dump_vtables.py` and `gen_header.py` first, and `--keep` retains generated build files under `$GARNET_LAYOUT_OUT/build/`.

Export a canonical layout fingerprint (containing only slot indices, instance sizes, and symbol names):

```bash
python3 tools/ioaccel-layout/export_fingerprint.py \
  --layout-out "$GARNET_LAYOUT_OUT" \
  --out "$GARNET_LAYOUT_OUT/layout-fingerprint.json" \
  --print-layout-id
```

### 4. Offline Unit Tests

```bash
python3 -m unittest discover -s tools/ioaccel-layout -p 'test_*.py'
```
