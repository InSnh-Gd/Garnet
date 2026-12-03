# Offline CI guard checks and native host ASan+UBSan test suites.

# ---------------------------------------------------------------------------
# 1. Static / CI guard tests
# ---------------------------------------------------------------------------
test(
  'ci-fast',
  py3,
  args: [garnet_src_root / 'tools/ci/check-all.py', '--ci-fast'],
  workdir: garnet_src_root,
  suite: ['ci'],
)

test(
  'sync-version-tests',
  py3,
  args: [garnet_src_root / 'tools/build/tests/test-sync-version.py'],
  workdir: garnet_src_root,
  suite: ['ci', 'version'],
)

test(
  'objc-direct-guard',
  py3,
  args: [
    garnet_src_root / 'tools/rdna4/check-objc-direct.py',
    garnet_src_root / 'src/garnet-metal',
  ],
  workdir: garnet_src_root,
  suite: ['ci', 'metal'],
)

# ---------------------------------------------------------------------------
# 2. src/garnet-accel/tests
# ---------------------------------------------------------------------------
accel_test_defs = [
  '-DBRING_ROOT="' + garnet_src_root + '"',
  '-DACCEL_ROOT="' + (garnet_src_root / 'src/garnet-accel') + '"',
]

accel_host_test = executable(
  'garnet-accel-host-test',
  files('../../src/garnet-accel/tests/host_test.cpp'),
  include_directories: inc_accel_src,
  cpp_args: garnet_host_test_cpp_args + accel_test_defs,
  link_args: garnet_host_test_link_args,
)

accel_latebind_test = executable(
  'garnet-accel-latebind-test',
  files('../../src/garnet-accel/tests/accel_latebind_test.cpp'),
  include_directories: inc_accel_src,
  cpp_args: garnet_host_test_cpp_args + accel_test_defs,
  link_args: garnet_host_test_link_args,
)

test('accel-host', accel_host_test, suite: ['host', 'accel'])
test('accel-latebind', accel_latebind_test, suite: ['host', 'accel'])
test(
  'accel-layout-paths',
  py3,
  args: [garnet_src_root / 'src/garnet-accel/tests/layout_paths_test.py'],
  workdir: garnet_src_root / 'src/garnet-accel/tests',
  suite: ['host', 'accel'],
)

# ---------------------------------------------------------------------------
# 3. src/garnet-opencl
# ---------------------------------------------------------------------------
opencl_probe_test = executable(
  'garnet-opencl-probe-test',
  files('../../src/garnet-opencl/tests/test-opencl-probe.c'),
  include_directories: inc_opencl,
  c_args: garnet_host_test_c_args,
  link_args: garnet_host_test_link_args,
)
test('opencl-probe', opencl_probe_test, suite: ['host', 'opencl'])

if has_vulkan_headers and prog_spirv_as.found()
  opencl_darwin_defs = garnet_host_system == 'darwin' ? ['-D_DARWIN_C_SOURCE'] : []
  opencl_lib_test = shared_library(
    'garnetopencl_test',
    files(
      '../../src/garnet-opencl/garnet_cl_icd.c',
      '../../src/garnet-opencl/garnet_cl_vk.c',
      '../../src/garnet-opencl/garnet_cl_compiler.c',
      '../../src/garnet-opencl/garnet_cl_runtime.c',
      '../../src/garnet-opencl/garnet_cl_mem.c',
      '../../src/garnet-opencl/garnet_cl_program.c',
    ),
    include_directories: inc_opencl,
    override_options: ['b_lundef=false'],
    c_args: garnet_host_test_c_args + ['-fvisibility=hidden'] + opencl_darwin_defs,
    link_args: garnet_host_test_link_args,
    dependencies: [dep_dl, dep_threads],
  )
  opencl_mock_vk = shared_library(
    'mock_radv_vk_test',
    files('../../src/garnet-opencl/tests/mock_vulkan_icd.c'),
    include_directories: inc_opencl,
    override_options: ['b_lundef=false'],
    c_args: garnet_host_test_c_args + ['-fvisibility=hidden'] + opencl_darwin_defs,
    link_args: garnet_host_test_link_args,
    dependencies: [dep_dl, dep_threads],
  )
  opencl_spv = custom_target(
    'opencl-vec-add-spv',
    input: files('../../src/garnet-opencl/tests/vec_add_scale.spvasm'),
    output: 'vec_add_scale.spv',
    command: [prog_spirv_as, '--target-env', 'vulkan1.2', '@INPUT@', '-o', '@OUTPUT@'],
  )
  opencl_icd_test = executable(
    'garnet-opencl-icd-test',
    files('../../src/garnet-opencl/tests/test-opencl-icd.c'),
    include_directories: inc_opencl,
    c_args: garnet_host_test_c_args + opencl_darwin_defs,
    link_args: garnet_host_test_link_args,
    link_with: opencl_lib_test,
    dependencies: [dep_dl, dep_m, dep_threads],
  )
  opencl_mock_clspv = custom_target(
    'opencl-mock-clspv',
    input: opencl_spv,
    output: 'mock_clspv.sh',
    command: [
      py3,
      '-c',
      '''import pathlib, sys
spv = pathlib.Path(sys.argv[1]).resolve()
out = pathlib.Path(sys.argv[2])
q = chr(34)
lines = [
    "#!/usr/bin/env bash",
    "set -euo pipefail",
    "dst=",
    "while [ $# -gt 0 ]; do",
    f"  if [ {q}$1{q} = -o ]; then dst=$2; shift 2; else shift; fi",
    "done",
    f"cp {q}{spv}{q} {q}$dst{q}",
]
out.write_text(chr(10).join(lines) + chr(10), encoding="utf-8")
out.chmod(0o755)
''',
      '@INPUT@',
      '@OUTPUT@',
    ],
  )
  test(
    'opencl-icd',
    opencl_icd_test,
    args: [opencl_spv.full_path(), opencl_mock_clspv.full_path()],
    depends: [opencl_mock_vk, opencl_spv, opencl_mock_clspv],
    env: {
      'GARNET_OPENCL_VK_ICD': opencl_mock_vk.full_path(),
      'GARNET_MOCK_VK_NAME': 'Garnet Simulated Compute GPU',
      'GARNET_MOCK_VK_CUS': '48',
      'GARNET_MOCK_VK_TIMESTAMP_PERIOD_NS': '0.4',
    },
    suite: ['host', 'opencl'],
  )
endif

# ---------------------------------------------------------------------------
# 4. src/garnet-display-audio
# ---------------------------------------------------------------------------
display_audio_core_test = executable(
  'garnet-display-audio-core-test',
  files(
    '../../src/garnet-display-audio/tests/test_display_audio_core.c',
    '../../src/garnet-display-audio/garnet_display_audio_core.c',
  ),
  include_directories: inc_display_audio,
  c_args: garnet_host_test_c_args,
  link_args: garnet_host_test_link_args,
  dependencies: [dep_m],
)
test('display-audio-core', display_audio_core_test, suite: ['host', 'audio'])

if garnet_host_system == 'linux'
  # --wrap=malloc conflicts with ASan's allocator interceptor, so this binary runs unsanitized.
  display_audio_zero_alloc_test = executable(
    'garnet-display-audio-zero-alloc-test',
    files(
      '../../src/garnet-display-audio/tests/test_display_audio_core.c',
      '../../src/garnet-display-audio/garnet_display_audio_core.c',
    ),
    include_directories: inc_display_audio,
    c_args: garnet_host_test_base_args + ['-DGARNET_TEST_WRAP_ALLOC'],
    link_args: [
      '-Wl,--wrap=malloc',
      '-Wl,--wrap=calloc',
      '-Wl,--wrap=realloc',
      '-Wl,--wrap=free',
    ],
    dependencies: [dep_m],
  )
  test('display-audio-zero-alloc', display_audio_zero_alloc_test, suite: ['host', 'audio'])
endif

# ---------------------------------------------------------------------------
# 5. src/garnet-afmf
# ---------------------------------------------------------------------------
afmf_policy_test = executable(
  'garnet-afmf-policy-test',
  files('../../src/garnet-afmf/tests/test_afmf_policy.c'),
  include_directories: inc_afmf,
  c_args: garnet_host_test_c_args,
  link_args: garnet_host_test_link_args,
  dependencies: [dep_m],
)
test('afmf-policy', afmf_policy_test, suite: ['host', 'afmf'])

afmf_shaders_test = executable(
  'garnet-afmf-shaders-test',
  files('../../src/garnet-afmf/tests/test_afmf_shaders.c'),
  include_directories: inc_afmf,
  c_args: garnet_host_test_c_args,
  link_args: garnet_host_test_link_args,
)
test(
  'afmf-shaders',
  afmf_shaders_test,
  args: [meson.current_build_dir()],
  suite: ['host', 'afmf'],
)

if has_vk_layer_header
  afmf_layer_test = executable(
    'garnet-afmf-layer-test',
    files(
      '../../src/garnet-afmf/tests/test_afmf_layer.c',
      '../../src/garnet-afmf/garnet_afmf_layer.c',
      '../../src/garnet-fx/garnet_plugin_host.c',
    ),
    include_directories: [inc_afmf, inc_fx, inc_sdk],
    c_args: garnet_host_test_c_args,
    link_args: garnet_host_test_link_args,
    dependencies: [dep_dl, dep_m, dep_threads],
  )
  test('afmf-layer', afmf_layer_test, suite: ['host', 'afmf'])
endif

# ---------------------------------------------------------------------------
# 6. src/garnet-gl
# ---------------------------------------------------------------------------
gl_platform_defs = garnet_host_system == 'darwin' ? ['-D_DARWIN_C_SOURCE'] : []
gl_platform_deps = garnet_host_system == 'darwin' ? [dependency('appleframeworks', modules: ['CoreFoundation'])] : [dep_dl]

gl_denylist_test = executable(
  'garnet-gl-denylist-test',
  files(
    '../../src/garnet-gl/tests/test_gl_denylist.c',
    '../../src/garnet-gl/garnet_gl_denylist.c',
    '../../src/garnet-gl/libGLzink.c',
  ),
  include_directories: inc_gl,
  override_options: ['c_std=c99'],
  c_args: garnet_host_test_c_args + gl_platform_defs + ['-DGARNET_GLZINK_TEST_EXPORTS'],
  link_args: garnet_host_test_link_args,
  dependencies: [dep_m, dep_threads] + gl_platform_deps,
)
test('gl-denylist', gl_denylist_test, suite: ['host', 'gl'])

if garnet_host_system == 'linux'
  gl_cli_test = executable(
    'garnet-gl-test-check',
    files('../../src/garnet-gl/garnet_gl_test.c'),
    include_directories: inc_gl,
    override_options: ['c_std=c99'],
    c_args: garnet_host_test_c_args,
    link_args: garnet_host_test_link_args,
    dependencies: [dep_dl],
  )
  test('gl-test-cli-help', gl_cli_test, args: ['--help'], suite: ['host', 'gl'])
endif

# ---------------------------------------------------------------------------
# 7. src/garnet-fx/tests
# ---------------------------------------------------------------------------
fx_frame_pacing_test = executable(
  'garnet-fx-frame-pacing-test',
  files('../../src/garnet-fx/tests/test-frame-pacing.c'),
  include_directories: inc_fx,
  c_args: garnet_host_test_c_args,
  link_args: garnet_host_test_link_args,
)
test('fx-frame-pacing', fx_frame_pacing_test, suite: ['host', 'fx'])

fx_fsr3_shaders_test = executable(
  'garnet-fx-fsr3-shaders-test',
  files('../../src/garnet-fx/tests/test-fsr3-shaders.c'),
  include_directories: inc_fx,
  c_args: garnet_host_test_c_args,
  link_args: garnet_host_test_link_args,
)
test('fx-fsr3-shaders', fx_fsr3_shaders_test, suite: ['host', 'fx'])

fx_plugins_dir = meson.current_build_dir() / 'fx-plugins'
fx_plugin_tmp_dir = meson.current_build_dir() / 'fx-plugin-tmp'

fx_plugin_bundle_stamp = custom_target(
  'garnet-fx-plugin-bundle-stage',
  input: garnet_fx_template_plugin,
  output: 'fx-plugin-bundle.stamp',
  command: [
    py3,
    garnet_src_root / 'meson/stage_fx_plugin.py',
    '--lib',
    '@INPUT@',
    '--plugins-dir',
    fx_plugins_dir,
    '--tmp-dir',
    fx_plugin_tmp_dir,
    '--stamp',
    '@OUTPUT@',
  ],
)

fx_plugin_system_test = executable(
  'garnet-fx-plugin-system-test',
  files(
    '../../src/garnet-fx/tests/test-plugin-system.c',
    '../../src/garnet-fx/garnet_plugin_host.c',
  ),
  include_directories: [inc_fx, inc_sdk],
  c_args: garnet_host_test_c_args,
  link_args: garnet_host_test_link_args,
  dependencies: [dep_dl, dep_threads],
)
test(
  'fx-plugin-system',
  fx_plugin_system_test,
  args: [fx_plugins_dir, fx_plugin_tmp_dir],
  depends: [fx_plugin_bundle_stamp],
  suite: ['host', 'fx'],
)

if has_vulkan_headers
  fx_image_plan_test = executable(
    'garnet-fx-image-plan-test',
    files('../../src/garnet-fx/tests/test-image-plan.c'),
    include_directories: inc_fx,
    c_args: garnet_host_test_c_args,
    link_args: garnet_host_test_link_args,
  )
  test('fx-image-plan', fx_image_plan_test, suite: ['host', 'fx'])
endif

# ---------------------------------------------------------------------------
# 8. src/garnet-pci-compat
# ---------------------------------------------------------------------------
pci_bar_compat_test = executable(
  'garnet-pci-bar-compat-test',
  files('../../src/garnet-pci-compat/tests/pci_bar_compat_test.cpp'),
  include_directories: inc_pci_compat_src,
  cpp_args: garnet_host_test_cpp_args,
  link_args: garnet_host_test_link_args,
)
test('pci-bar-compat', pci_bar_compat_test, suite: ['host', 'pci-compat'])

# ---------------------------------------------------------------------------
# 9. shared/latebind
# ---------------------------------------------------------------------------
latebind_contract_test = executable(
  'test_latebind_contract',
  files('../../shared/latebind/tests/test_latebind_contract.cpp'),
  include_directories: inc_shared_latebind,
  cpp_args: garnet_host_test_cpp_args,
  link_args: garnet_host_test_link_args,
)
test('test_latebind_contract', latebind_contract_test, suite: ['host', 'latebind'])
