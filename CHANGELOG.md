# Changelog

## 0.2.1

- Fixed the Android GLES `CustomLayerHost::initialize` implementation and supplied standalone Android Gradle settings in `gradle.properties`.
- Fixed iOS `FogOfWarStyleLayer` rendering with the Metal R8 fog mask.

## 0.2.0

- Added autonomous zero-coupling C11 typed log sink in `fog-prep` (`tv_fog_log_register_sink`, `tv_fog_log_set_channel_level`, `tv_fog_log_get_channel_level`, `tv_fog_log_event_name`, `tv_fog_log_channel_name`, `tv_fog_log_key_name`, `tv_fog_log_dict_version`) with fixed `128 B` POD `tv_fog_log_record_t` records, numeric `sdk.fog.*` channels, and mandatory per-field `sensitivity = NONE|GEO|PHI|PATH` (`ADR-006`).
- Added `MapLibre` Release `ERROR` hard clamp (`tv_fog_log_set_runtime_profile`, `tv_fog_maplibre_ingest_event`, plus iOS and Android `MapLibreLogClamp`), discarding raw tile URLs, `z/x/y` coordinates, and free-form text.
- Added isolated Android GLES (`libtraverse_mapfog_gl.so`) numeric-only `40 B` POD diagnostics bridge (`tv_fog_gl_register_log_sink`, `tv_fog_gl_get_diag_stats`) with zero C++ strings and zero heap allocations on the 60fps GL thread.

## 0.1.0 — Walking Skeleton (`B1-split`)

- Implemented worker-thread double-buffered C++20/C11 `fog-prep` (`tv_fog_prep_*`): spatial parent-bucket (`Res 6/7`) culling, simplified `40–60 m` corridor capsules, zoom LOD (`z0–z9` clusters vs `z10+` detail), camera-anchor-relative `float32` packing, generation-tagged stale-frame discard, explicit refcount ownership, `40K/500K` `T-4` stress benchmark (`p95 <= 8.0 ms`), and 500-iteration concurrent race test.
- Implemented iOS/macOS Swift + Metal `MapFogEngine`: `MapFogEngineController`, `FogVisualConfig` (`0.70–0.85` clamp, forced static fog during recording), `RenderBudgetMode` (`60/20/0`), `CameraPose` (`0–60°`), `StyledPolyline`, `GeoMarker`, `FogVisibilityProducer`, strictly isolated `OffscreenFogSnapshotRenderer`, bundled `Shaders/FogOfWar.metal` (Pass 1 half-res `r8Unorm` cutout + Pass 2 fullscreen blend), and `#if canImport(MapLibre)` `MLNCustomStyleLayer` adapter.
- Implemented Android Kotlin 1:1 API (`MapEngineController`, `OffscreenFogSnapshotRenderer`, `FogLayerNative`) and isolated `libtraverse_mapfog_gl.so` (`NDK r28`, `c++_static`, 16 KB `PT_LOAD`, GLSL ES 3.00 Pass 1 `GL_R8` FBO + Pass 2 fullscreen shader, POD-only C11 handoff, and `contextLost`/`surfaceRecreate`/`styleReload` lifecycle recovery).
- Updated `examples/demo-app/` to run the end-to-end `40K/500K` Berlin Tiergarten synthetic stress flow, static-fog recording toggle, and isolated offscreen snapshot check.
