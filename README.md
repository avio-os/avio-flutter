<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/avio-assets/hero-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="docs/avio-assets/hero-light.svg">
    <img alt="avio-flutter — Avio's Flutter/Impeller engine fork with 79 desktop patches" src="docs/avio-assets/hero-light.svg" width="100%">
  </picture>
</p>

<p align="center">
  <a href="#prebuilt-engine-releases">Prebuilt Releases</a> ·
  <a href="#engine-boundary">Engine Boundary</a> ·
  <a href="#what-this-fork-changes">79 Avio Patches</a> ·
  <a href="#building-from-source">Build from Source</a> ·
  <a href="#upstream-flutter">Upstream Flutter</a>
</p>

<br>

**`avio-flutter`** is Avio's fork of [Flutter](https://github.com/flutter/flutter) (`3.49.0-0.2.pre` upstream base), carrying **79 targeted patches** across the C++ embedder, Impeller Vulkan/GLES backend, `dart:ui`, and `packages/flutter` to run Avio's Wayland desktop shell and first-party Linux apps at native refresh rates.

`DEPS`, `bin/`, and `packages/flutter_tools/` remain **unmodified** relative to the pinned upstream commit so Avio's Dart test harness (`scripts/flutter-test-harness.sh`) can pair the fork's `dart:ui` and framework directly with upstream's prebuilt host tools in CI.

---

## Prebuilt engine releases

Most contributors never need to compile the C++ Flutter engine. Verified, fontconfig-enabled `x86_64` and `aarch64` archives (`debug`, `profile`, `release`) are published on [**GitHub Releases**](https://github.com/avio-os/avio-flutter/releases) matching `avio/config/engine/main.env`:

```sh
# From an avio checkout (downloads, checks SHA-256, verifies 9-symbol ELF ABI & fontconfig):
scripts/fetch-flutter-engine.sh --mode profile

# Fetch all x86_64 modes (debug, profile, release) or Apple Silicon cross-build (aarch64):
scripts/fetch-flutter-engine.sh --mode all
scripts/fetch-flutter-engine.sh --arch aarch64 --mode release
```

---

## Engine boundary

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/avio-assets/engine-boundary-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="docs/avio-assets/engine-boundary-light.svg">
    <img alt="Avio Flutter engine fork ABI boundary and Impeller patches" src="docs/avio-assets/engine-boundary-light.svg" width="100%">
  </picture>
</p>

## What this fork changes

| Subsystem | Highlights from the 79 Avio patches |
|---|---|
| **Zero-copy Wayland presentation** | `FlutterEnginePublishDmabufTexture` exports rendered Impeller frames directly as DMA-BUF textures to `avio-shell-host` with explicit sync fences. |
| **Per-display scheduling** | `FlutterEngineSetViewDisplay`, `OnVsyncForDisplayWithOpportunity`, `ScheduleFrameForDisplayViewsWithRequestKind`, and per-display idle boundaries prevent multi-monitor frame contention. |
| **Impeller Vulkan & Coverage AA** | Hardware bounded clear for Coverage AA partial repaint, bounded `RenderPassVK` caching, async Vulkan PSO cache, BGRA8 coverage, Direct1x scissor, aspect-aware `LayerRegion` bank, tight blur mask bounds, and 1 MiB color glyph atlas. |
| **GLES portability** | `FlutterEngineRegisterOpenGLSelectedTarget` / `UnregisterOpenGLSelectedTarget`, render-only backdrop region leases, and bounded GLES resource lifecycle policy for software/VM/GLES hosts. |
| **Desktop ergonomics & memory** | Retained compositor material nodes in `dart:ui` (`avio_material_scene`), desktop hit-region routing beneath client windows, on-demand GTK semantics (zero idle cost when no assistive client reads), and mandatory fontconfig fallback (`skia_use_fontconfig` + `flutter_use_fontconfig`). |

### Required embedder ABI symbols

`avio/scripts/check-flutter-engine-abi.sh` verifies that every engine binary exports all 9 Avio embedder symbols and proves that the compositor binary (`/usr/bin/avio`) **never** links `libflutter_engine.so`:

- `FlutterEnginePublishDmabufTexture`
- `FlutterEngineSetViewDisplay`
- `FlutterEngineOnVsyncForDisplay`
- `FlutterEngineOnVsyncForDisplayWithOpportunity`
- `FlutterEngineGetAvioExtensionCapabilities`
- `FlutterEngineScheduleFrameForDisplayViewsWithRequestKind`
- `FlutterEngineRequestAvioRenderResourceReport`
- `FlutterEngineRegisterOpenGLSelectedTarget`
- `FlutterEngineUnregisterOpenGLSelectedTarget`

---

## Building from source

Only required when modifying C++ engine code. Keep this checkout at the pinned commit in `avio/config/engine/main.env` and build from `avio`:

```sh
cd ../avio

# Build host x86_64 variants (release, profile, debug) and print SHA-256 pins
scripts/build-flutter-engine.sh --arch x86_64

# Cross-build Apple Silicon (aarch64) variants on an x86_64 host
scripts/build-flutter-engine.sh --arch aarch64
```

Every variant is configured with `--enable-fontconfig --enable-vulkan --stripped` and checked automatically by `scripts/check-flutter-engine-abi.sh` and `scripts/check-flutter-engine-fonts.sh`.

---

<a id="upstream-flutter"></a>
<details>
<summary><strong>Upstream Flutter</strong> (links &amp; license)</summary>

<br>

This repository forks [flutter/flutter](https://github.com/flutter/flutter). Upstream documentation lives at [docs.flutter.dev](https://docs.flutter.dev) and [`docs/README.md`](docs/README.md).

</details>

## License

`BSD-3-Clause` — upstream Flutter's license is preserved in full ([LICENSE](LICENSE)).
