# Garnet FX Plugin SDK (`v1`)

Clean-room MIT C ABI for external MetalFX and AFMF effect plugins.

## Headers

- `sdk/include/garnet_plugin_v1.h`: API-agnostic plugin core exporting a single symbol `garnet_plugin_get_entry_v1()` with `describe()` and `query_interface()`. Has no Vulkan header dependency.
- `sdk/include/garnet_framegen_v1.h`: `"garnet.framegen.v1"` frame-generation interface supporting both engine-assisted (`GARNET_FG_CAP_ENGINE_ASSISTED`) and color-only (`GARNET_FG_CAP_COLOR_ONLY`) frame generation, optional multi-frame generation (`GARNET_FG_CAP_MULTI_FRAME`), dynamic `required_host_features` gating, and zero-copy borrowed Vulkan 1.4 handles.

## Bundle Format (`.garnetfx`)

Plugins live in the user directory `~/Library/Application Support/Garnet/Plugins/<plugin_id>.garnetfx/`:

```text
<plugin_id>.garnetfx/
  Contents/
    Info.plist
    manifest.json
    MacOS/
      lib<name>.dylib      (or .so on Linux host tests)
    Frameworks/            (optional, loaded via @loader_path/../Frameworks)
    Resources/
      weights/             (optional, passed via host->bundle_resource_dir)
```

`Contents/manifest.json` schema:

```json
{
  "schema_version": 1,
  "abi_version": 1,
  "plugin_id": "org.garnet.example.template-fg",
  "display_name": "Example Template Frame Generator",
  "version": "1.0.0",
  "vendor": "Garnet Project",
  "library": "Contents/MacOS/libgarnet_template_fg.dylib",
  "sha256": "<64-lowercase-hex-sha256-of-library>",
  "interfaces": ["garnet.framegen.v1"],
  "capabilities": ["engine_assisted", "color_only", "multi_frame", "fp16_hdr", "bgra8_sdr"]
}
```

## Runtime Contract

1. **Stateless `describe()`**: Called inside an isolated subprocess (`garnetctl plugin probe --json`) before installation and during diagnostics. Must never initialize Vulkan, Metal, or allocate GPU resources.
2. **In-process zero-copy `encode()`**: Records compute commands directly into the host `VkCommandBuffer` using the borrowed `VkDevice` and native `VkImage`/`VkImageView` handles (compatible with `VK_IMAGE_LAYOUT_GENERAL`). Never create a separate `VkDevice`, never call `vkQueueSubmit`, and never block on `vkQueueWaitIdle` or `vkDeviceWaitIdle`.
3. **Async resource retirement**: Return temporary per-frame allocations through `garnet_fg_submission_v1_t { context, release }`; the host invokes `release(context)` once the GPU fence retires.
4. **Security & Library Validation on macOS**:
   - The host verifies `O_NOFOLLOW` on every path component, rejects binaries carrying `com.apple.quarantine`, and verifies the binary SHA-256 once at load time.
   - Under macOS Library Validation (`CS_REQUIRE_LV`), unsigned, ad-hoc, or third-party Developer ID plugins run in non-LV apps (Steam, CrossOver/Wine, open-source ports, CLI tools). Hardened-Runtime LV apps only permit plugins signed under a trusted anchor; if `dlopen()` is refused by system policy, Garnet automatically falls back to built-in FSR 3.1 / WMMA ML-FG.

## Reference Template

See [examples/fx-plugin-template/](../examples/fx-plugin-template/) for a buildable clean-room MIT template plugin.
