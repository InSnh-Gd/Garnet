project(
  'garnet',
  ['c', 'cpp'],
  version: run_command(
    'python3',
    'meson/query_version.py',
    '--repo-root',
    meson.current_source_dir(),
    '--field',
    'semver_str',
    check: true,
  ).stdout().strip(),
  license: 'MIT',
  meson_version: '>=1.1.0',
  default_options: [
    'c_std=c11',
    'cpp_std=c++17',
    'warning_level=2',
  ],
)

fs = import('fs')
py3 = find_program('python3', required: true)
cc = meson.get_compiler('c')
cpp = meson.get_compiler('cpp')

garnet_src_root = meson.project_source_root()
garnet_build_root = meson.project_build_root()
garnet_host_system = host_machine.system()
garnet_host_cpu = host_machine.cpu_family()

# ---------------------------------------------------------------------------
# SSOT version metadata from VERSION.json via tools/build/sync-version.py
# ---------------------------------------------------------------------------
version_probe = run_command(
  py3,
  files('meson/query_version.py'),
  '--repo-root',
  garnet_src_root,
  check: true,
)

garnet_ver = {}
foreach line : version_probe.stdout().strip().split('\n')
  if line != '' and line.contains('=')
    kv = line.split('=')
    garnet_ver += {kv[0]: kv[1]}
  endif
endforeach

garnet_channel_opt = get_option('garnet_channel')
if garnet_channel_opt != garnet_ver['channel']
  warning(
    'Configured garnet_channel=' + garnet_channel_opt
    + ' differs from VERSION.json channel=' + garnet_ver['channel'],
  )
endif

garnet_chips = get_option('garnet_chips')
if garnet_chips.length() == 0
  error('garnet_chips must include at least one target ASIC family (navi44, navi48)')
endif

garnet_version_header = custom_target(
  'garnet-version-header',
  output: 'garnet_version_generated.h',
  input: files('VERSION.json', 'deps/deps.lock', 'tools/build/sync-version.py'),
  command: [
    py3,
    '@INPUT2@',
    '--repo-root',
    garnet_src_root,
    '--generate',
    '--out-header',
    '@OUTPUT@',
  ],
  build_by_default: true,
)

# ---------------------------------------------------------------------------
# Compiler optimization, LTO, PGO, kernel, and ASan flag policies
# ---------------------------------------------------------------------------
garnet_lto = get_option('garnet_lto')
garnet_pgo = get_option('garnet_pgo')
garnet_pgo_profdata = get_option('garnet_pgo_profdata')
garnet_enable_asan = get_option('garnet_enable_asan')
garnet_embed_fw = get_option('garnet_embed_fw')
garnet_sign_ca_dir = get_option('garnet_sign_ca_dir')

# Userspace release targets: -march=x86-64-v3 on x86_64 + opt-in LTO/PGO.
garnet_userspace_release_c_args = ['-O2', '-fvisibility=hidden', '-Wall', '-Wextra', '-Werror']
garnet_userspace_release_cpp_args = ['-O2', '-fvisibility=hidden', '-Wall', '-Wextra', '-Werror']
garnet_userspace_release_link_args = []
garnet_userspace_v3_active = false

if garnet_host_cpu == 'x86_64'
  if cc.has_argument('-march=x86-64-v3')
    garnet_userspace_release_c_args += ['-march=x86-64-v3']
    garnet_userspace_release_cpp_args += ['-march=x86-64-v3']
    garnet_userspace_v3_active = true
  else
    error('x86_64 userspace release targets require -march=x86-64-v3 support')
  endif
endif

# LTO policy: default thin, opt-in full (matching GARNET_LTO_MODE=full|fat), or none.
# Never applied to kernel translation units or ASan test binaries.
garnet_lto_c_args = []
garnet_lto_link_args = []
garnet_lto_env_mode = 'off'
garnet_lto_rust_mode = 'off'
garnet_lto_effective = 'none'

if garnet_lto == 'thin'
  garnet_lto_env_mode = 'thin'
  garnet_lto_rust_mode = 'thin'
  if cc.get_id() == 'clang'
    garnet_lto_c_args = ['-flto=thin']
    garnet_lto_link_args = ['-flto=thin']
    if garnet_host_system == 'darwin'
      garnet_lto_link_args += ['-Wl,-cache_path_lto,' + (garnet_build_root / '.lto-cache')]
    endif
    garnet_lto_effective = '-flto=thin'
  elif cc.has_argument('-flto=auto')
    # GCC lacks ThinLTO; fall back to parallel LTO unless Clang is selected.
    garnet_lto_c_args = ['-flto=auto']
    garnet_lto_link_args = ['-flto=auto']
    garnet_lto_effective = '-flto=auto (gcc fallback; use clang for -flto=thin)'
  else
    error('garnet_lto=thin requested but C compiler does not support LTO')
  endif
elif garnet_lto == 'full'
  garnet_lto_env_mode = 'full'
  garnet_lto_rust_mode = 'fat'
  if cc.get_id() == 'clang'
    garnet_lto_c_args = ['-flto=full']
    garnet_lto_link_args = ['-flto=full']
    garnet_lto_effective = '-flto=full'
  elif cc.has_argument('-flto=1')
    garnet_lto_c_args = ['-flto=1']
    garnet_lto_link_args = ['-flto=1']
    garnet_lto_effective = '-flto=1 (gcc fallback; use clang for -flto=full)'
  else
    error('garnet_lto=full requested but C compiler does not support LTO')
  endif
endif

garnet_userspace_release_c_args += garnet_lto_c_args
garnet_userspace_release_cpp_args += garnet_lto_c_args
garnet_userspace_release_link_args += garnet_lto_link_args

# PGO policy: fail closed when profdata is missing or compiler lacks LLVM instrumentation.
garnet_pgo_c_args = []
garnet_pgo_link_args = []
garnet_pgo_effective = 'off'

if garnet_pgo == 'generate'
  if cc.get_id() != 'clang'
    error('garnet_pgo=generate requires Clang (-fprofile-instr-generate)')
  endif
  pgo_gen_flag = garnet_pgo_profdata != '' ? '-fprofile-instr-generate=' + garnet_pgo_profdata : '-fprofile-instr-generate'
  garnet_pgo_c_args = [pgo_gen_flag]
  garnet_pgo_link_args = [pgo_gen_flag]
  garnet_pgo_effective = pgo_gen_flag
elif garnet_pgo == 'use'
  if cc.get_id() != 'clang'
    error('garnet_pgo=use requires Clang (-fprofile-instr-use=...)')
  endif
  if garnet_pgo_profdata == ''
    error('garnet_pgo=use requires -Dgarnet_pgo_profdata=/path/to/profile.profdata')
  endif
  if not fs.is_file(garnet_pgo_profdata)
    error('garnet_pgo_profdata file not found: ' + garnet_pgo_profdata)
  endif
  pgo_use_flag = '-fprofile-instr-use=' + garnet_pgo_profdata
  # Allow partial training profiles without failing -Werror on cold translation units.
  garnet_pgo_c_args = [
    pgo_use_flag,
    '-Wno-profile-instr-unprofiled',
    '-Wno-profile-instr-out-of-date',
  ]
  garnet_pgo_link_args = [pgo_use_flag]
  garnet_pgo_effective = pgo_use_flag
endif

garnet_userspace_release_c_args += garnet_pgo_c_args
garnet_userspace_release_cpp_args += garnet_pgo_c_args
garnet_userspace_release_link_args += garnet_pgo_link_args

# Kernel policy: strictly no hardware FP/SIMD, no red-zone, no LTO, no x86-64-v3.
garnet_kernel_nofp_args = [
  '-mkernel',
  '-Os',
  '-mno-sse',
  '-mno-sse2',
  '-mno-avx',
  '-mno-mmx',
  '-mno-80387',
  '-mno-red-zone',
  '-msoft-float',
  '-fno-jump-tables',
  '-Wframe-larger-than=3072',
  '-Werror=frame-larger-than',
]

# Host test policy: -O1 -g, ASan+UBSan when enabled, never LTO.
garnet_host_test_base_args = ['-O1', '-g', '-fno-omit-frame-pointer', '-Wall', '-Wextra', '-Werror']
garnet_host_test_san_args = []
if garnet_enable_asan
  garnet_host_test_san_args = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
endif

garnet_host_test_c_args = garnet_host_test_base_args + garnet_host_test_san_args
if cc.get_id() == 'gcc'
  # Upstream Makefiles compile host C suites with Clang; suppress GCC-only truncation noise under -Werror.
  garnet_host_test_c_args += ['-Wno-format-truncation']
endif
garnet_host_test_cpp_args = garnet_host_test_base_args + garnet_host_test_san_args
garnet_host_test_link_args = garnet_host_test_san_args

# Common host dependencies and optional toolchain detection.
dep_m = cc.find_library('m', required: false)
dep_dl = cc.find_library('dl', required: false)
dep_threads = dependency('threads', required: true)
garnet_vk_include_dir = get_option('garnet_vk_include_dir')
garnet_vk_c_args = []
if garnet_vk_include_dir != ''
  if not fs.is_dir(garnet_vk_include_dir)
    error('garnet_vk_include_dir directory not found: ' + garnet_vk_include_dir)
  endif
  garnet_vk_c_args = ['-I' + garnet_vk_include_dir]
endif
has_vulkan_headers = cc.has_header('vulkan/vulkan_core.h', args: garnet_vk_c_args)
has_vk_layer_header = cc.has_header('vulkan/vk_layer.h', args: garnet_vk_c_args)
has_vk_video_headers = cc.has_header('vulkan/vulkan.h', args: garnet_vk_c_args) and cc.has_header(
  'vk_video/vulkan_video_codec_av1std_decode.h',
  args: garnet_vk_c_args,
) and cc.has_header(
  'vk_video/vulkan_video_codec_vp9std_decode.h',
  args: garnet_vk_c_args,
)
prog_spirv_as = find_program('spirv-as', required: false)

# Shared include directories rooted at project source root.
inc_accel_src = include_directories('src/garnet-accel/src')
inc_opencl = include_directories('src/garnet-opencl')
inc_display_audio = include_directories('src/garnet-display-audio')
inc_afmf = include_directories('src/garnet-afmf')
inc_gl = include_directories('src/garnet-gl')
inc_fx = include_directories('src/garnet-fx')
inc_sdk = include_directories('sdk/include')
inc_pci_compat_src = include_directories('src/garnet-pci-compat/src')
inc_shared_latebind = include_directories('shared/latebind')
inc_emu_rdna4 = include_directories('tools/emu/rdna4')
inc_emu_qemu = include_directories('tools/emu/qemu')
inc_dcn41 = include_directories('src/dcn41')
inc_garnet_src = include_directories('src/garnet/src')
inc_garnet_amd = include_directories('src/garnet/src/amd')
inc_garnet_dcn = include_directories('src/garnet/src/dcn')
inc_garnet_hosttest_shim = include_directories('src/garnet/hosttest/shim')
inc_garnet_v030 = include_directories('src/garnet/v030')
inc_garnet_metal = include_directories('src/garnet-metal')
inc_garnet_vt = include_directories('src/garnet-vt')
inc_garnet_va_gva = include_directories('src/garnet-va-gva')
inc_garnet_media_ext = include_directories('src/garnet-media-ext')

# Pure-C userspace release libraries exercising x86-64-v3 + LTO/PGO flags on host builds.
garnet_display_audio_core_release = shared_library(
  'garnet_display_audio_core_release',
  files('src/garnet-display-audio/garnet_display_audio_core.c'),
  include_directories: inc_display_audio,
  c_args: garnet_userspace_release_c_args,
  link_args: garnet_userspace_release_link_args,
  dependencies: [dep_m],
  build_by_default: true,
)

garnet_fx_template_plugin = shared_library(
  'garnet_template_fg',
  files('examples/fx-plugin-template/template_fg_plugin.c'),
  include_directories: inc_sdk,
  c_args: garnet_userspace_release_c_args,
  link_args: garnet_userspace_release_link_args,
  build_by_default: true,
)

# Offline CI checks and native host test suites.
subdir('meson/tests')

# macOS-only gated targets (kexts, GarnetMetal, Garnet.app, signing).
macos_opt = get_option('garnet_enable_macos_targets')
if macos_opt.enabled() and garnet_host_system != 'darwin'
  error('garnet_enable_macos_targets=enabled requires a macOS (darwin) host')
endif
garnet_macos_targets_active = macos_opt.disable_auto_if(garnet_host_system != 'darwin').allowed()
if garnet_macos_targets_active
  subdir('meson/macos')
endif

# ---------------------------------------------------------------------------
# Configure summary
# ---------------------------------------------------------------------------
summary(
  {
    'SemVer': garnet_ver['semver_str'],
    'Display Version': garnet_ver['display_version'],
    'Apple Kext Version': garnet_ver['apple_kext_version'],
    'Bundle Build': garnet_ver['bundle_build'],
    'VERSION.json Channel': garnet_ver['channel'],
    'Configured Channel': garnet_channel_opt,
    'Git SHA': garnet_ver['git_sha_short'],
    'Build UUID': garnet_ver['build_uuid'],
    'Darwin Kernel Range': garnet_ver['min_darwin_kernel'] + ' .. ' + garnet_ver['max_darwin_kernel'],
    'ABI native_grnt': garnet_ver['abi_native_grnt'],
    'ABI metal_ops': garnet_ver['abi_metal_ops'],
    'ABI display_ops': garnet_ver['abi_display_ops'],
    'ABI m2vrt_abi': garnet_ver['abi_m2vrt_abi'],
    'ABI fx_plugin': garnet_ver['abi_fx_plugin'],
  },
  section: 'Version & ABI (VERSION.json SSOT)',
)

summary(
  {
    'Host System': garnet_host_system + ' (' + garnet_host_cpu + ')',
    'C Compiler': cc.get_id() + ' ' + cc.version(),
    'C++ Compiler': cpp.get_id() + ' ' + cpp.version(),
    'Target Chips': ', '.join(garnet_chips),
    'Kernel Embed Firmware': garnet_embed_fw ? 'enabled (GARNET_EMBED_FW=1)' : 'disabled (GARNET_EMBED_FW=0)',
    'Userspace x86-64-v3': garnet_userspace_v3_active,
    'Userspace LTO Option': garnet_lto + ' (' + garnet_lto_effective + ', GARNET_LTO_MODE=' + garnet_lto_env_mode + '/' + garnet_lto_rust_mode + ')',
    'Userspace PGO': garnet_pgo + ' (' + garnet_pgo_effective + ')',
    'Kernel FP/SIMD Policy': ' '.join(garnet_kernel_nofp_args) + ' (LTO disabled)',
    'Host Tests ASan+UBSan': garnet_enable_asan ? 'enabled (LTO disabled)' : 'disabled (LTO disabled)',
    'Vulkan Headers': has_vulkan_headers,
    'Vulkan Video Headers': has_vk_video_headers,
    'macOS Targets': garnet_macos_targets_active ? 'enabled' : 'gated (non-darwin host)',
    'Signing CA Dir': garnet_sign_ca_dir != '' ? garnet_sign_ca_dir : 'unset',
  },
  section: 'Build & Optimization Policy',
)
