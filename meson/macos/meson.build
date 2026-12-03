# macOS-only build and signing hooks (active only when host_machine.system() == 'darwin').
# Delegates kernel extensions, GarnetMetal.bundle, Garnet.app, and AMFIAnchor signing
# to their canonical build rules while propagating Meson SSOT options (chips, LTO, CA dir).

prog_make = find_program('make', required: true)
prog_bash = find_program('bash', required: true)
prog_swift = find_program('swift', required: false)

macos_stage = garnet_build_root / 'macos'
chips_arg = 'CHIPS=' + ' '.join(garnet_chips)
metal_opt_baseline = garnet_lto == 'none' ? '1' : '0'

# Kernel extensions: always built without LTO and without hardware FP/SIMD
# (see garnet_kernel_nofp_args in root meson.build).
run_target(
  'garnet-kext',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet',
    chips_arg,
    'GARNET_EMBED_FW=0',
    'GARNET_BOOTKC_LATEBIND=1',
    'BUILD=' + (macos_stage / 'garnet-kext'),
    'all',
    'check-kernel-fp',
    'check-dml21-kernel',
  ],
)

run_target(
  'garnet-accel-kext',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet-accel',
    'GARNET_BOOTKC_LATEBIND=1',
    'BUILD=' + (macos_stage / 'garnet-accel-kext'),
    'all',
  ],
)

run_target(
  'garnet-pci-compat-kext',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet-pci-compat',
    'BUILD=' + (macos_stage / 'garnet-pci-compat-kext'),
    'all',
  ],
)

# GarnetMetal.bundle: honors garnet_lto (thin/full/none) and x86-64-v3 policy.
run_target(
  'garnet-metal-bundle',
  command: [
    prog_bash,
    garnet_src_root / 'src/garnet-metal/build.sh',
  ],
  env: {
    'GARNET_METAL_OUT': macos_stage / 'garnet-metal',
    'GARNET_OPT_BASELINE': metal_opt_baseline,
    'GARNET_LTO_MODE': garnet_lto_env_mode,
  },
)

# Garnet.app + garnetctl (Swift CLI + SwiftUI app).
run_target(
  'garnet-app',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet-app',
    'BUILD=' + (macos_stage / 'garnet-app'),
    'all',
  ],
)

if prog_swift.found()
  test(
    'garnet-core-swift-tests',
    prog_swift,
    args: ['run', '--package-path', garnet_src_root / 'src/garnet-app', 'GarnetCoreTests'],
    suite: ['macos', 'swift'],
  )
endif

# Userspace audio HAL driver and OpenCL ICD.
run_target(
  'garnet-display-audio-driver',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet-display-audio',
    'GARNET_OPT_BASELINE=' + metal_opt_baseline,
    'BUILD=' + (macos_stage / 'display-audio'),
    'bundle',
  ],
)

run_target(
  'garnet-opencl-lib',
  command: [
    prog_make,
    '-C', garnet_src_root / 'src/garnet-opencl',
    'GARNET_OPT_BASELINE=' + metal_opt_baseline,
    'BUILD=' + (macos_stage / 'opencl'),
    'lib',
  ],
)

# AMFIAnchor signing hook (requires explicit -Dgarnet_sign_ca_dir=<path>).
if garnet_sign_ca_dir != ''
  run_target(
    'garnet-sign-metal-bundle',
    command: [
      prog_bash,
      garnet_src_root / 'tools/rdna4/sign-with-anchor.sh',
      garnet_sign_ca_dir,
      macos_stage / 'garnet-metal/GarnetMetal.bundle',
    ],
  )
  run_target(
    'garnet-sign-display-audio',
    command: [
      prog_bash,
      garnet_src_root / 'tools/rdna4/sign-with-anchor.sh',
      garnet_sign_ca_dir,
      macos_stage / 'display-audio/GarnetDisplayAudio.driver',
    ],
  )
  run_target(
    'garnet-sign-opencl-lib',
    command: [
      prog_bash,
      garnet_src_root / 'tools/rdna4/sign-with-anchor.sh',
      garnet_sign_ca_dir,
      macos_stage / 'opencl/libgarnetopencl.dylib',
    ],
  )
endif
