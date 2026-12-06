# Garnet FX Plugin Reference Template (MIT)

Minimal standalone C11 plugin implementing `garnet_plugin_v1` and `garnet.framegen.v1` from `sdk/include/`.

## Build

```bash
make -C examples/fx-plugin-template
```

This produces `examples/fx-plugin-template/build/org.garnet.example.template-fg.garnetfx/` containing `Contents/Info.plist`, `Contents/manifest.json` (with computed SHA-256), and `Contents/MacOS/libgarnet_template_fg.dylib` (`.so` on Linux).

## Probe & Install (macOS)

```bash
garnetctl plugin probe --json examples/fx-plugin-template/build/org.garnet.example.template-fg.garnetfx
garnetctl plugin install examples/fx-plugin-template/build/org.garnet.example.template-fg.garnetfx
garnetctl fx set --framegen plugin --plugin org.garnet.example.template-fg
```

Or drag the `.garnetfx` directory directly into the **MetalFX & Plugins** tab in `Garnet.app`.
