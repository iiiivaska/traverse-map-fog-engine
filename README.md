# `map-fog-engine` (`B1-split`)

Autonomous MapLibre Native + Fog of War rendering SDK combining:

1. **`fog-prep`** (`C++20 / C11 ABI`, `tv_fog_*`): worker-thread double-buffered CPU viewport culling (`Res 6/7` parent spatial buckets, `40–60 m` simplified corridor capsules, zoom LOD `z0–z9` clusters vs `z10+` detail, generation-tagged stale-frame discard, explicit refcounted buffer slots, `40K/500K` `p95 <= 8.0 ms` stress benchmark).
2. **iOS / macOS (`ios/`, SwiftPM root `Package.swift`)**: `CFogPrep` + `MapFogEngine` Swift wrapper, real Metal 2-pass shaders (`Shaders/FogOfWar.metal`: half-res `r8Unorm` cutout + fullscreen Fog of War blend), `FogVisibilityProducer`, isolated `OffscreenFogSnapshotRenderer`, and `#if canImport(MapLibre)` `MLNCustomStyleLayer`.
3. **Android (`android/`)**: 1:1 Kotlin API (`MapEngineController`, `OffscreenFogSnapshotRenderer`, `SurfaceView` default on `org.maplibre.gl:android-sdk-opengl:13.8.0`) + isolated `libtraverse_mapfog_gl.so` (`NDK r28`, `c++_static`, 16 KB `PT_LOAD`, GLSL ES 3.00 `GL_R8` + fullscreen shader, POD-only C11 handoff, full `styleReload` / `surfaceRecreate` lifecycle recovery).

## Standalone Build & Stress Benchmark

```bash
cmake -S . -B build -DTRAVERSE_UNIFIED_BUILD=OFF
cmake --build build
ctest --test-dir build --output-on-failure
```

## SwiftPM Verification (macOS / iOS)

```bash
swift test
```
