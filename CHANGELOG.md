# Changelog

## 0.1.0 — Walking Skeleton (`B1-split`)

- Implemented worker-thread double-buffered C++20/C11 `fog-prep` (`tv_fog_prep_*`): spatial parent-bucket (`Res 6/7`) culling, simplified `40–60 m` corridor capsules, zoom LOD (`z0–z9` clusters vs `z10+` detail), camera-anchor-relative `float32` packing, generation-tagged stale-frame discard, explicit refcount ownership, `40K/500K` `T-4` stress benchmark (`p95 <= 8.0 ms`), and 500-iteration concurrent race test.
- Implemented iOS/macOS Swift + Metal `MapFogEngine`: `MapFogEngineController`, `FogVisualConfig` (`0.70–0.85` clamp, forced static fog during recording), `RenderBudgetMode` (`60/20/0`), `CameraPose` (`0–60°`), `StyledPolyline`, `GeoMarker`, `FogVisibilityProducer`, strictly isolated `OffscreenFogSnapshotRenderer`, bundled `Shaders/FogOfWar.metal` (Pass 1 half-res `r8Unorm` cutout + Pass 2 fullscreen blend), and `#if canImport(MapLibre)` `MLNCustomStyleLayer` adapter.
- Implemented Android Kotlin 1:1 API (`MapEngineController`, `OffscreenFogSnapshotRenderer`, `FogLayerNative`) and isolated `libtraverse_mapfog_gl.so` (`NDK r28`, `c++_static`, 16 KB `PT_LOAD`, GLSL ES 3.00 Pass 1 `GL_R8` FBO + Pass 2 fullscreen shader, POD-only C11 handoff, and `contextLost`/`surfaceRecreate`/`styleReload` lifecycle recovery).
- Updated `examples/demo-app/` to run the end-to-end `40K/500K` Berlin Tiergarten synthetic stress flow, static-fog recording toggle, and isolated offscreen snapshot check.
