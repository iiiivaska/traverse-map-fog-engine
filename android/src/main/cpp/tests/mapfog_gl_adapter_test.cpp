#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

extern "C" {

typedef struct tv_fog_gl_geometry_view_t {
    uint64_t generation_id;
    double anchor_mercator_x;
    double anchor_mercator_y;
    double zoom;
    const float* cell_vertices_xyr;
    const float* capsule_vertices;
    uint32_t culled_cell_count;
    uint32_t culled_capsule_count;
    uint32_t lod_mode;
    uint32_t dirty;
    uint32_t slot_index;
    uint32_t stale_discarded_count;
    uint64_t data_version;
    uint64_t prep_time_us;
} tv_fog_gl_geometry_view_t;

typedef struct tv_fog_gl_lifecycle_stats_t {
    uint64_t pass1_render_count;
    uint64_t pass1_skip_count;
    uint64_t initialize_count;
    uint64_t context_lost_count;
    uint64_t style_reload_count;
    uint64_t deinitialize_count;
    uint32_t mask_width;
    uint32_t mask_height;
} tv_fog_gl_lifecycle_stats_t;

typedef struct tv_fog_gl_diag_record_t {
    uint32_t struct_size;
    uint32_t event_id;
    uint32_t gl_error_code;
    uint32_t slot_index;
    uint32_t dropped_stale_frames;
    uint32_t reserved;
    uint64_t frame_us;
    uint64_t generation_id;
} tv_fog_gl_diag_record_t;

typedef struct tv_fog_gl_diag_stats_t {
    uint64_t gl_error_count;
    uint64_t last_frame_us;
    uint32_t last_gl_error_code;
    uint32_t last_slot_index;
    uint32_t last_dropped_stale_frames;
    uint32_t reserved;
} tv_fog_gl_diag_stats_t;

typedef void (*tv_fog_gl_log_sink_fn)(const tv_fog_gl_diag_record_t* record, void* ctx);

uint32_t tv_fog_gl_adapter_abi_version(void);
uint32_t tv_fog_gl_register_log_sink(tv_fog_gl_log_sink_fn fn, void* ctx);
void tv_fog_gl_get_diag_stats(void* state_handle, tv_fog_gl_diag_stats_t* out_stats);
void* tv_fog_gl_state_create(void);
void tv_fog_gl_state_destroy(void* state_handle);
uint32_t tv_fog_gl_upload_geometry(void* state_handle, const tv_fog_gl_geometry_view_t* geom);
void tv_fog_gl_notify_style_reload(void* state_handle);
void tv_fog_gl_notify_surface_recreate(void* state_handle);
uint32_t tv_fog_gl_evaluate_pass1_mvp(
    void* state_handle,
    uint32_t viewport_w,
    uint32_t viewport_h,
    const float* anchored_mvp16
);
uint32_t tv_fog_gl_make_anchored_mvp(
    const double* proj16,
    double anchor_x,
    double anchor_y,
    double zoom,
    float* out_mvp16
);
uint32_t tv_fog_gl_render_offscreen_pass1(
    void* state_handle,
    uint32_t viewport_w,
    uint32_t viewport_h,
    double min_lat,
    double max_lat,
    double min_lon,
    double max_lon
);
void tv_fog_gl_get_stats(void* state_handle, tv_fog_gl_lifecycle_stats_t* out_stats);

} // extern "C"

#define REQUIRE(cond, msg)                                                   \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__,   \
                         (msg));                                             \
            return EXIT_FAILURE;                                             \
        }                                                                    \
    } while (0)

int main() {
    REQUIRE(tv_fog_gl_adapter_abi_version() == 1u, "GL adapter ABI version mismatch");

    struct DiagCapture {
        uint32_t count{0u};
        uint32_t style_reloads{0u};
        uint32_t context_losses{0u};
        uint32_t last_slot{0u};
        uint32_t last_stale{0u};
    } diag_cap;
    auto diag_sink = [](const tv_fog_gl_diag_record_t* rec, void* ctx) {
        if (rec == nullptr || ctx == nullptr || rec->struct_size != sizeof(tv_fog_gl_diag_record_t)) {
            return;
        }
        auto* c = static_cast<DiagCapture*>(ctx);
        ++c->count;
        if (rec->event_id == 3u) ++c->style_reloads;
        if (rec->event_id == 2u) ++c->context_losses;
        c->last_slot = rec->slot_index;
        c->last_stale = rec->dropped_stale_frames;
    };
    auto dummy_diag = [](const tv_fog_gl_diag_record_t*, void*) {};
    REQUIRE(tv_fog_gl_register_log_sink(nullptr, nullptr) == 0u, "null GL diag sink rejected");
    REQUIRE(tv_fog_gl_register_log_sink(diag_sink, &diag_cap) == 1u, "first GL diag sink succeeds");
    REQUIRE(tv_fog_gl_register_log_sink(dummy_diag, nullptr) == 0u, "second GL diag sink rejected");

    // 1. Regression test for MapLibre world-space scaling [0, 512 * 2^zoom] at z14.
    const double zoom = 14.0;
    const double world_scale = 512.0 * std::pow(2.0, zoom); // 8,388,608.0
    const double anchor_x = 0.5371;
    const double anchor_y = 0.3282;
    const double world_anchor_x = anchor_x * world_scale;
    const double world_anchor_y = anchor_y * world_scale;
    const double half_span = 512.0;

    // Column-major MapLibre world-space orthographic projection centered on world_anchor.
    const std::array<double, 16> proj0 = {
        1.0 / half_span, 0.0, 0.0, 0.0,
        0.0, -1.0 / half_span, 0.0, 0.0,
        0.0, 0.0, 1.0, 0.0,
        -world_anchor_x / half_span, world_anchor_y / half_span, 0.0, 1.0
    };

    std::array<float, 16> mvp0{};
    REQUIRE(tv_fog_gl_make_anchored_mvp(proj0.data(), anchor_x, anchor_y, zoom, mvp0.data()) == 1u,
            "tv_fog_gl_make_anchored_mvp failed");

    // Relative origin (0, 0) must project to NDC (0, 0).
    REQUIRE(std::abs(mvp0[12]) < 1e-4f && std::abs(mvp0[13]) < 1e-4f,
            "Anchored origin failed to map to NDC (0, 0) in MapLibre world units");
    // Relative offset (+256 / world_scale, 0) must map to NDC x = +0.5.
    const float rel_dx = static_cast<float>(256.0 / world_scale);
    const float ndc_x = mvp0[0] * rel_dx + mvp0[12];
    REQUIRE(std::abs(ndc_x - 0.5f) < 1e-4f,
            "Normalized Mercator offset did not scale into MapLibre [0, 512*2^zoom] world units");

    // 2. Regression tests for data_version persistence and camera MVP (bearing) invalidation.
    void* state = tv_fog_gl_state_create();
    REQUIRE(state != nullptr, "tv_fog_gl_state_create failed");

    const std::array<float, 3> cell_xyr = {0.0f, 0.0f, 0.00001f};
    tv_fog_gl_geometry_view_t v1{};
    v1.generation_id = 1u;
    v1.data_version = 1u;
    v1.anchor_mercator_x = anchor_x;
    v1.anchor_mercator_y = anchor_y;
    v1.zoom = zoom;
    v1.cell_vertices_xyr = cell_xyr.data();
    v1.culled_cell_count = 1u;
    v1.lod_mode = 1u;
    v1.dirty = 1u;
    v1.slot_index = 2u;
    v1.stale_discarded_count = 3u;
    REQUIRE(tv_fog_gl_upload_geometry(state, &v1) == 1u, "upload v1 failed");

    // First frame runs Pass 1.
    REQUIRE(tv_fog_gl_evaluate_pass1_mvp(state, 1080u, 2400u, mvp0.data()) == 1u,
            "First frame must run Pass 1");

    // Identical clean geometry + identical MVP skips Pass 1.
    tv_fog_gl_geometry_view_t v1_clean = v1;
    v1_clean.generation_id = 2u;
    v1_clean.dirty = 0u;
    REQUIRE(tv_fog_gl_upload_geometry(state, &v1_clean) == 1u, "upload v1_clean failed");
    REQUIRE(tv_fog_gl_evaluate_pass1_mvp(state, 1080u, 2400u, mvp0.data()) == 0u,
            "Unchanged clean geometry and MVP must skip Pass 1");

    // Regression: explored cells updated -> worker emits dirty gen=3 (data_version=2), then
    // supersedes it with clean gen=4 (data_version=2, dirty=0) BEFORE GPU renders a frame.
    tv_fog_gl_geometry_view_t v2_dirty = v1;
    v2_dirty.generation_id = 3u;
    v2_dirty.data_version = 2u;
    v2_dirty.dirty = 1u;
    REQUIRE(tv_fog_gl_upload_geometry(state, &v2_dirty) == 1u, "upload v2_dirty failed");

    tv_fog_gl_geometry_view_t v2_clean = v2_dirty;
    v2_clean.generation_id = 4u;
    v2_clean.dirty = 0u;
    REQUIRE(tv_fog_gl_upload_geometry(state, &v2_clean) == 1u, "upload v2_clean failed");

    // Pass 1 MUST run because data_version advanced from 1 -> 2 since last rendered Pass 1!
    REQUIRE(tv_fog_gl_evaluate_pass1_mvp(state, 1080u, 2400u, mvp0.data()) == 1u,
            "Clean generation with newer data_version must not be skipped before Pass 1 renders");

    // Next identical frame skips Pass 1 again.
    REQUIRE(tv_fog_gl_evaluate_pass1_mvp(state, 1080u, 2400u, mvp0.data()) == 0u,
            "Second evaluation at same data_version and MVP must skip Pass 1");

    // Regression: viewport moves A -> B with SAME data_version=2, worker emits dirty then clean
    // before GPU frame renders (new anchor + cell count, dirty=0) -> Pass 1 MUST run!
    const std::array<float, 6> two_cells_xyr = {0.0f, 0.0f, 0.00001f, 0.0001f, 0.0001f, 0.00001f};
    tv_fog_gl_geometry_view_t vp_b_clean = v2_clean;
    vp_b_clean.generation_id = 5u;
    vp_b_clean.anchor_mercator_x = anchor_x + 0.001;
    vp_b_clean.anchor_mercator_y = anchor_y - 0.001;
    vp_b_clean.cell_vertices_xyr = two_cells_xyr.data();
    vp_b_clean.culled_cell_count = 2u;
    vp_b_clean.dirty = 0u;
    REQUIRE(tv_fog_gl_upload_geometry(state, &vp_b_clean) == 1u, "upload vp_b_clean failed");
    REQUIRE(tv_fog_gl_evaluate_pass1_mvp(state, 1080u, 2400u, mvp0.data()) == 1u,
            "Viewport B clean generation with same data_version must trigger Pass 1");

    // Regression: camera rotates 180 deg (bearing change) with unchanged clean geometry -> Pass 1 MUST run.
    const std::array<double, 16> proj180 = {
        -1.0 / half_span, 0.0, 0.0, 0.0,
        0.0, 1.0 / half_span, 0.0, 0.0,
        0.0, 0.0, 1.0, 0.0,
        world_anchor_x / half_span, -world_anchor_y / half_span, 0.0, 1.0
    };
    std::array<float, 16> mvp180{};
    REQUIRE(tv_fog_gl_make_anchored_mvp(proj180.data(), anchor_x, anchor_y, zoom, mvp180.data()) == 1u,
            "tv_fog_gl_make_anchored_mvp 180 deg failed");
    REQUIRE(tv_fog_gl_evaluate_pass1_mvp(state, 1080u, 2400u, mvp180.data()) == 1u,
            "Camera bearing rotation must invalidate screen-space R8 mask and run Pass 1");

    // Gate 8: styleReload and surfaceRecreate each force Pass 1 redraw even on identical MVP.
    tv_fog_gl_notify_style_reload(state);
    REQUIRE(tv_fog_gl_evaluate_pass1_mvp(state, 1080u, 2400u, mvp180.data()) == 1u,
            "styleReload must force Pass 1 redraw");
    tv_fog_gl_notify_surface_recreate(state);
    REQUIRE(tv_fog_gl_evaluate_pass1_mvp(state, 1080u, 2400u, mvp180.data()) == 1u,
            "surfaceRecreate must force Pass 1 redraw");

    tv_fog_gl_lifecycle_stats_t stats{};
    tv_fog_gl_get_stats(state, &stats);
    REQUIRE(stats.pass1_render_count == 6u, "Expected exactly 6 Pass 1 renders");
    REQUIRE(stats.pass1_skip_count == 2u, "Expected exactly 2 Pass 1 skips");
    REQUIRE(stats.style_reload_count == 1u && stats.context_lost_count == 1u,
            "Lifecycle counters mismatch");
    REQUIRE(stats.mask_width == 540u && stats.mask_height == 1200u,
            "Half-res R8 mask dimensions mismatch");

    // Regression: on non-Android hosts without an EGL/GLES context, offscreen Pass 1 MUST NOT
    // report fake GPU execution success.
    REQUIRE(tv_fog_gl_render_offscreen_pass1(state, 1080u, 1080u, 52.500, 52.530, 13.330, 13.390) == 0u,
            "Offscreen Pass 1 must honestly return 0 when no Android EGL/GLES context is available");

    tv_fog_gl_diag_stats_t diag_stats{};
    tv_fog_gl_get_diag_stats(state, &diag_stats);
    REQUIRE(diag_stats.last_slot_index == 2u && diag_stats.last_dropped_stale_frames == 3u,
            "GL numeric diag stats mismatch");
    REQUIRE(diag_cap.count >= 8u && diag_cap.style_reloads == 1u && diag_cap.context_losses == 1u,
            "GL numeric POD sink did not capture expected lifecycle events");

    tv_fog_gl_state_destroy(state);

    // 3. Soak test: 1000 lifecycle cycles of create/upload/styleReload/surfaceRecreate/destroy under ASan/LSan.
    for (uint32_t cycle = 0u; cycle < 1000u; ++cycle) {
        void* soak_state = tv_fog_gl_state_create();
        REQUIRE(soak_state != nullptr, "soak tv_fog_gl_state_create failed");
        tv_fog_gl_geometry_view_t sv = v1;
        sv.generation_id = static_cast<uint64_t>(cycle) + 100u;
        sv.data_version = static_cast<uint64_t>(cycle) + 10u;
        sv.dirty = 1u;
        REQUIRE(tv_fog_gl_upload_geometry(soak_state, &sv) == 1u, "soak upload failed");
        tv_fog_gl_notify_style_reload(soak_state);
        REQUIRE(tv_fog_gl_evaluate_pass1_mvp(soak_state, 1080u, 2400u, mvp0.data()) == 1u,
                "soak styleReload pass1 failed");
        tv_fog_gl_notify_surface_recreate(soak_state);
        REQUIRE(tv_fog_gl_evaluate_pass1_mvp(soak_state, 1080u, 2400u, mvp180.data()) == 1u,
                "soak surfaceRecreate pass1 failed");
        tv_fog_gl_state_destroy(soak_state);
    }

    std::printf("mapfog_gl_adapter regression + 1000-cycle soak test: PASS (renders=%llu, skips=%llu)\n",
                static_cast<unsigned long long>(stats.pass1_render_count),
                static_cast<unsigned long long>(stats.pass1_skip_count));
    return EXIT_SUCCESS;
}
