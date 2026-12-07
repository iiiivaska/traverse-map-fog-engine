#ifndef TV_FOG_CORE_H
#define TV_FOG_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TV_FOG_CORE_ABI_VERSION 1u
#define TV_FOG_H3_PIN_MAJOR 4u

/* Packed float32 stride per cell/cluster disc: [rel_merc_x, rel_merc_y, radius_merc]. */
#define TV_FOG_CELL_FLOAT_STRIDE 3u
/* Packed float32 stride per corridor capsule: [ax, ay, bx, by, radius_merc]. */
#define TV_FOG_CAPSULE_FLOAT_STRIDE 5u

#if defined(_WIN32) || defined(__CYGWIN__)
#  define TV_FOG_API __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#  define TV_FOG_API __attribute__((visibility("default")))
#else
#  define TV_FOG_API
#endif

typedef enum tv_fog_status_t {
    TV_FOG_OK = 0,
    TV_FOG_ERR_INVALID_ARG = 1,
    TV_FOG_ERR_OUT_OF_MEMORY = 2,
    TV_FOG_ERR_STALE_GENERATION = 3,
    TV_FOG_ERR_NO_BUFFER_READY = 4,
    TV_FOG_ERR_BUSY = 5
} tv_fog_status_t;

typedef enum tv_fog_lod_mode_t {
    TV_FOG_LOD_CLUSTERS = 0, /* z0..z9: aggregated Res 4..6 parent-bucket glow clusters */
    TV_FOG_LOD_DETAIL = 1    /* z10+: frustum-culled Res 10 cells + corridor capsules (40-60 m) */
} tv_fog_lod_mode_t;

typedef struct tv_fog_buffer_t {
    uint8_t* data;
    size_t len;
} tv_fog_buffer_t;

/* Explored H3 cell input with parent spatial bucket ID (Res 6/7) and center coordinates. */
typedef struct tv_fog_cell_input_t {
    uint64_t cell_id;
    uint64_t parent_bucket_id;
    double center_lat;
    double center_lon;
    float radius_m;
    uint32_t reserved;
} tv_fog_cell_input_t;

/* Ordered polyline point used to build simplified corridor capsules (40-60 m default). */
typedef struct tv_fog_corridor_point_t {
    double lat;
    double lon;
    float radius_m;
    uint32_t segment_break; /* Non-zero starts a new disconnected corridor strip */
} tv_fog_corridor_point_t;

/* Camera frustum / viewport parameters submitted to the fog-prep worker thread. */
typedef struct tv_fog_viewport_t {
    double min_lat;
    double max_lat;
    double min_lon;
    double max_lon;
    double zoom;
    float pitch_deg;        /* Clamped to [0.0, 60.0] */
    float pad_ratio;        /* Extra frustum margin ratio, e.g. 0.15 */
    uint64_t generation_id; /* Strictly monotonic per camera or dataset update */
} tv_fog_viewport_t;

/* Flat POD viewport geometry handle handed across C11 ABI to Metal / isolated GLES adapter.
 * All vertex coordinates are camera-anchor-relative normalized Mercator float32 values to
 * prevent high-zoom (z14-z18) float32 precision jitter.
 */
typedef struct tv_fog_geometry_t {
    uint64_t generation_id;
    double anchor_mercator_x;
    double anchor_mercator_y;
    double zoom;
    const float* cell_vertices_xyr; /* culled_cell_count * TV_FOG_CELL_FLOAT_STRIDE floats */
    const float* capsule_vertices;  /* culled_capsule_count * TV_FOG_CAPSULE_FLOAT_STRIDE floats */
    uint32_t culled_cell_count;
    uint32_t culled_capsule_count;
    uint32_t lod_mode;              /* tv_fog_lod_mode_t */
    uint32_t dirty;                 /* 1 if R8 Pass 1 redraw is required, 0 if unchanged */
    uint32_t slot_index;            /* Buffer slot identifier for tv_fog_prep_release_buffer */
    uint32_t stale_discarded_count; /* Cumulative stale viewport jobs discarded by worker */
    uint64_t data_version;          /* Monotonic explored cell / corridor dataset version */
    uint64_t prep_time_us;          /* CPU culling + packing duration in microseconds */
} tv_fog_geometry_t;

/* Opaque worker-thread double-buffered fog-prep instance. */
typedef struct tv_fog_prep_t tv_fog_prep_t;

/* Returns the compiled C11 ABI version for map-fog-engine/fog-prep. */
TV_FOG_API uint32_t tv_fog_abi_version(void);

/* Returns the pinned Uber H3 major version (4) for cross-SDK parity checks. */
TV_FOG_API uint32_t tv_fog_h3_pin_major(void);

/* Allocates a zero-initialized byte buffer owned by fog-prep. */
TV_FOG_API tv_fog_status_t tv_fog_buffer_alloc(size_t len, tv_fog_buffer_t* out_buf);

/* Releases a buffer allocated by tv_fog_* APIs and resets its fields to zero. */
TV_FOG_API void tv_fog_buffer_free(tv_fog_buffer_t* buf);

/* Creates an isolated fog-prep instance with a dedicated culling worker thread. */
TV_FOG_API tv_fog_status_t tv_fog_prep_create(tv_fog_prep_t** out_handle);

/* Stops the worker thread cleanly and releases all resources owned by the instance. */
TV_FOG_API void tv_fog_prep_destroy(tv_fog_prep_t* handle);

/* Replaces the explored cell dataset and rebuilds parent-bucket spatial acceleration indices. */
TV_FOG_API tv_fog_status_t tv_fog_prep_set_explored_cells(
    tv_fog_prep_t* handle,
    const tv_fog_cell_input_t* cells,
    size_t count
);

/* Replaces the explored corridor point stream, simplifying and bucketing 40-60 m capsules. */
TV_FOG_API tv_fog_status_t tv_fog_prep_set_corridors(
    tv_fog_prep_t* handle,
    const tv_fog_corridor_point_t* points,
    size_t count
);

/* Submits a viewport to the worker thread; supersedes any older pending or in-flight generation. */
TV_FOG_API tv_fog_status_t tv_fog_prep_submit_viewport(
    tv_fog_prep_t* handle,
    const tv_fog_viewport_t* viewport
);

/* Non-blocking acquire of the latest prepared geometry buffer (increments slot refcount).
 * Caller MUST pair every TV_FOG_OK return with tv_fog_prep_release_buffer().
 */
TV_FOG_API tv_fog_status_t tv_fog_prep_acquire_latest(
    tv_fog_prep_t* handle,
    tv_fog_geometry_t* out_geom
);

/* Waits up to timeout_ms for a geometry buffer with generation_id >= min_generation_id.
 * Caller MUST pair every TV_FOG_OK return with tv_fog_prep_release_buffer().
 */
TV_FOG_API tv_fog_status_t tv_fog_prep_wait_latest(
    tv_fog_prep_t* handle,
    uint64_t min_generation_id,
    uint32_t timeout_ms,
    tv_fog_geometry_t* out_geom
);

/* Releases an acquired geometry buffer slot so the worker may safely reuse it. */
TV_FOG_API void tv_fog_prep_release_buffer(
    tv_fog_prep_t* handle,
    tv_fog_geometry_t* geom
);

/* Deterministic synchronous preparation path for unit tests and isolated offscreen snapshots.
 * Caller MUST pair every TV_FOG_OK return with tv_fog_prep_release_buffer().
 */
TV_FOG_API tv_fog_status_t tv_fog_prep_prepare_sync(
    tv_fog_prep_t* handle,
    const tv_fog_viewport_t* viewport,
    tv_fog_geometry_t* out_geom
);

#ifdef __cplusplus
}
#endif

#endif /* TV_FOG_CORE_H */
