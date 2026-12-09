# Garnet FX plugin reference template (MIT)

Minimal standalone C11 plugin implementing `garnet_plugin_v1` and `garnet.framegen.v1` from `sdk/include/`.

## Build

```bash
make -C examples/fx-plugin-template
```

This produces `examples/fx-plugin-template/build/org.garnet.example.template-fg.garnetfx/` containing `Contents/Info.plist`, `Contents/manifest.json` (with computed SHA-256), and `Contents/MacOS/libgarnet_template_fg.dylib` (`.so` on Linux).

## Probe and install (macOS)

```bash
garnetctl plugin probe --json examples/fx-plugin-template/build/org.garnet.example.template-fg.garnetfx
garnetctl plugin install examples/fx-plugin-template/build/org.garnet.example.template-fg.garnetfx
garnetctl fx set --framegen plugin --plugin org.garnet.example.template-fg
```

You can also drag the `.garnetfx` bundle into the MetalFX & Plugins tab in `Garnet.app`.
