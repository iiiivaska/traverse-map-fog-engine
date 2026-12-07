# `map-fog-engine` API Contract (`B1-split`)

- **ABI Version**: `TV_FOG_CORE_ABI_VERSION = 1u`
- **Export Prefix**: `tv_fog_*` (compiled with `-fvisibility=hidden`; public entry points marked `TV_FOG_API`)
- **Cross-`.so` Boundary**: Only flat C11 POD `tv_fog_geometry_t` / `tv_fog_gl_geometry_view_t` handles cross into isolated `libtraverse_mapfog_gl.so` (`NDK r28`, `c++_static`, 16 KB `PT_LOAD`).
- **High-Zoom Precision**: `fog-prep` emits camera-anchor-relative `float32` Mercator coordinates paired with double-precision `(anchor_mercator_x, anchor_mercator_y)` to eliminate `z14–z18` vertex jitter.

## 1. C11 `fog-prep` ABI (`fog-prep/include/tv_fog_core.h`, `v0.2.0`)

| Symbol | Signature | Semantics |
| --- | --- | --- |
| `tv_fog_abi_version` | `uint32_t tv_fog_abi_version(void)` | Returns `TV_FOG_CORE_ABI_VERSION` (`1u`). |
| `tv_fog_h3_pin_major` | `uint32_t tv_fog_h3_pin_major(void)` | Returns pinned H3 major version (`4u`). |
| `tv_fog_buffer_alloc` | `tv_fog_status_t tv_fog_buffer_alloc(size_t len, tv_fog_buffer_t* out_buf)` | Allocates a zero-initialized byte buffer owned by `fog-prep`. |
| `tv_fog_buffer_free` | `void tv_fog_buffer_free(tv_fog_buffer_t* buf)` | Frees a buffer allocated by `tv_fog_*` and resets fields to zero. |
| `tv_fog_prep_create` | `tv_fog_status_t tv_fog_prep_create(tv_fog_prep_t** out_handle)` | Creates an isolated worker-thread double-buffered `fog-prep` instance. |
| `tv_fog_prep_destroy` | `void tv_fog_prep_destroy(tv_fog_prep_t* handle)` | Joins worker thread cleanly and releases all buffers. |
| `tv_fog_prep_set_explored_cells` | `tv_fog_status_t tv_fog_prep_set_explored_cells(tv_fog_prep_t* h, const tv_fog_cell_input_t* cells, size_t count)` | Replaces explored cells and rebuilds parent-bucket (`Res 6/7`) spatial AABB acceleration indices. |
| `tv_fog_prep_set_corridors` | `tv_fog_status_t tv_fog_prep_set_corridors(tv_fog_prep_t* h, const tv_fog_corridor_point_t* points, size_t count)` | Simplifies ordered polyline points into spatially bucketed `40–60 m` corridor capsules. |
| `tv_fog_prep_submit_viewport` | `tv_fog_status_t tv_fog_prep_submit_viewport(tv_fog_prep_t* h, const tv_fog_viewport_t* viewport)` | Submits monotonic `generation_id` viewport to worker thread; supersedes stale queued/in-flight work immediately. |
| `tv_fog_prep_acquire_latest` | `tv_fog_status_t tv_fog_prep_acquire_latest(tv_fog_prep_t* h, tv_fog_geometry_t* out_geom)` | Non-blocking acquire of latest ready buffer slot (increments explicit refcount). |
| `tv_fog_prep_wait_latest` | `tv_fog_status_t tv_fog_prep_wait_latest(tv_fog_prep_t* h, uint64_t min_gen, uint32_t timeout_ms, tv_fog_geometry_t* out_geom)` | Waits up to `timeout_ms` for a buffer with `generation_id >= min_gen` (increments explicit refcount). |
| `tv_fog_prep_release_buffer` | `void tv_fog_prep_release_buffer(tv_fog_prep_t* h, tv_fog_geometry_t* geom)` | Releases slot refcount and resets pointers in `geom`. |
| `tv_fog_prep_prepare_sync` | `tv_fog_status_t tv_fog_prep_prepare_sync(tv_fog_prep_t* h, const tv_fog_viewport_t* viewport, tv_fog_geometry_t* out_geom)` | Deterministic synchronous culling/LOD path for tests and isolated offscreen snapshots. |

### Zoom LOD Policy (`tv_fog_lod_mode_t`)

- `zoom < 10.0` (`TV_FOG_LOD_CLUSTERS`): emits aggregated parent-bucket cluster discs (`0` capsules).
- `zoom >= 10.0` (`TV_FOG_LOD_DETAIL`): emits frustum-culled Res 10 cell discs (`3 floats/cell`) + simplified corridor capsules (`5 floats/capsule`).

## 2. iOS Swift / Metal (`ios/Sources/MapFogEngine/`)

- `MapFogEngineController` (conforms to `FogVisibilityProducer`): manages live `fog-prep` worker handle, `MetalFogPipeline` (`Shaders/FogOfWar.metal` Pass 1 half-res `r8Unorm` cutout with `MTLBlendOperation.min` + Pass 2 fullscreen composite), `FogVisualConfig` (`opacity` clamped `0.70...0.85`, `isRecordingActive` forces static fog), `RenderBudgetMode` (`interactive60Fps` / `hudCruise20Fps` / `background0Fps`), `CameraPose` (`pitchDeg 0...60`), `StyledPolyline`, and `GeoMarker`.
- `OffscreenFogSnapshotRenderer`: owns an isolated `tv_fog_prep_t` handle and isolated `MetalFogPipeline`; never reads or mutates the live `FogVisibilityProducer` R8 texture cache.
- `FogOfWarStyleLayer` (`#if canImport(MapLibre) && canImport(Metal)`): `MLNCustomStyleLayer` adapter compositing above roads and 3D `fill-extrusion` buildings.

## 3. Android Kotlin / GLESv3 (`android/`)

- 1:1 semantic parity with Swift: `MapEngineController` (implements `FogVisibilityProducer`, `AutoCloseable`, defaults to `SurfaceView` via `MapLibreMapOptions().textureMode(false)` on `org.maplibre.gl:android-sdk-opengl:13.8.0`), `FogVisualConfig`, `RenderBudgetMode`, `CameraPose`, `StyledPolyline`, `GeoMarker`, `OffscreenFogSnapshotRenderer`.
- Isolated `libtraverse_mapfog_gl.so` (`android/src/main/cpp/mapfog_gl_adapter.cpp` + `shaders/fog_of_war_gles3.glsl`): GLSL ES 3.00 Pass 1 (`GL_R8` FBO with `GL_MIN` blending + explicit TBDR clear) + Pass 2 fullscreen triangle blend, bounds-checked `DirectByteBuffer` JNI POD handoff, and full lifecycle recovery across `initialize -> contextLost/surfaceRecreate -> styleReload -> deinitialize`.

## 4. Zero-Coupling Typed C11 Logging, MapLibre Clamp & Numeric GLES Diagnostics (`ADR-006`, added in `v0.2.0`)

### `fog-prep` Typed C11 Log Symbols (`tv_fog_core.h`)

| Symbol | Signature | Semantics |
| --- | --- | --- |
| `tv_fog_log_register_sink` | `tv_fog_status_t tv_fog_log_register_sink(tv_fog_log_sink_fn fn, void* ctx)` | Registers one-time immutable process-lifetime `128 B` POD log sink strictly before creating any `fog-prep` handle (`TV_FOG_ERR_INVALID_ARG` on repeat). |
| `tv_fog_log_set_channel_level` | `void tv_fog_log_set_channel_level(uint16_t channel_id, tv_fog_log_level_t min_level)` | Atomically updates minimum emit level per numeric `sdk.fog.*` channel (`sdk.fog.maplibre` enforces runtime profile floor). |
| `tv_fog_log_get_channel_level` | `tv_fog_log_level_t tv_fog_log_get_channel_level(uint16_t channel_id)` | Reads current effective atomic minimum emit level for a channel. |
| `tv_fog_log_set_runtime_profile` | `void tv_fog_log_set_runtime_profile(tv_fog_log_profile_t profile)` | Sets Release (`sdk.fog.maplibre` hard-clamped to `ERROR`), Beta/Diagnostic (`WARN`), or Debug (`DEBUG`). |
| `tv_fog_maplibre_ingest_event` | `void tv_fog_maplibre_ingest_event(tv_fog_log_level_t severity, uint32_t category_code, int32_t status_code)` | Emits typed numeric `sdk.fog.maplibre` events under the Release `ERROR` clamp with zero URLs, tile `z/x/y`, or free text. |
| `tv_fog_log_event_name` | `const char* tv_fog_log_event_name(uint16_t event_id)` | Static compile-time event dictionary decoder (zero allocation, never returns `NULL`). |
| `tv_fog_log_channel_name` | `const char* tv_fog_log_channel_name(uint16_t channel_id)` | Static compile-time channel dictionary decoder (zero allocation, never returns `NULL`). |
| `tv_fog_log_key_name` | `const char* tv_fog_log_key_name(uint16_t key_id)` | Static compile-time KV key dictionary decoder (zero allocation, never returns `NULL`; fields carry `sensitivity = NONE\|GEO\|PHI\|PATH`). |
| `tv_fog_log_dict_version` | `uint16_t tv_fog_log_dict_version(void)` | Returns `TV_FOG_LOG_DICT_VERSION` (`1u`). |

### Platform Clamp & Isolated Android GLES POD Bridge (`libtraverse_mapfog_gl.so`)

- iOS `MapLibreLogClamp` (`MLNLoggingConfiguration`) & Android `MapLibreLogClamp` (`Logger.setLoggerDefinition`): discard raw URLs, tile `z/x/y` coordinates, and free text; clamp Release to `ERROR`.
- `tv_fog_gl_register_log_sink(tv_fog_gl_log_sink_fn fn, void* ctx)` & `tv_fog_gl_get_diag_stats(void* state_handle, tv_fog_gl_diag_stats_t* out_stats)`: one-time immutable numeric-only `40 B` POD diagnostics bridge (`0` C++ strings, `0` `const char*`, `0` heap allocations on 60fps GL thread).
