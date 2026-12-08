#include "fog_gl_shaders.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <type_traits>
#include <vector>

#if defined(__ANDROID__)
#  include <EGL/egl.h>
#  include <GLES3/gl3.h>
#  include <jni.h>
#  if __has_include(<mln/style/layers/custom_layer_host.hpp>)
#    include <mln/style/layers/custom_layer_host.hpp>
#    include <mln/style/layers/custom_layer_render_parameters.hpp>
#    define TV_HAS_MAPLIBRE_PREFAB 1
#  endif
#endif

extern "C" {

// ABI-locked POD layout matching tv_fog_geometry_t (TV_FOG_CORE_ABI_VERSION = 1).
// ZERO C++ STL objects ever cross the boundary between libtraverse_native_core.so
// and isolated libtraverse_mapfog_gl.so (ADR-005 §3.1 B1-split).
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

typedef struct tv_fog_gl_style_t {
    float tint_r;
    float tint_g;
    float tint_b;
    float tint_a;
    float opacity;          // Clamped [0.70, 0.85]
    float edge_softness;    // Clamped [0.0, 1.0]
    uint32_t shimmer_enabled;
    uint32_t budget_mode;   // 0=60fps, 1=20fps, 2=0fps
} tv_fog_gl_style_t;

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

typedef enum tv_fog_gl_diag_event_t {
    TV_FOG_GL_EV_NONE = 0,
    TV_FOG_GL_EV_INITIALIZE = 1,
    TV_FOG_GL_EV_CONTEXT_LOST = 2,
    TV_FOG_GL_EV_STYLE_RELOAD = 3,
    TV_FOG_GL_EV_DEINITIALIZE = 4,
    TV_FOG_GL_EV_FRAME_PASS = 5,
    TV_FOG_GL_EV_GL_ERROR = 6
} tv_fog_gl_diag_event_t;

// INVARIANT (ADR-006 §3.2): strictly numeric POD across libtraverse_mapfog_gl.so (0 strings, 0 heap allocs).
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

static_assert(std::is_standard_layout_v<tv_fog_gl_geometry_view_t>,
              "POD layout required across .so boundary");
static_assert(std::is_trivially_copyable_v<tv_fog_gl_geometry_view_t>,
              "Trivially copyable POD required across .so boundary");
static_assert(std::is_standard_layout_v<tv_fog_gl_style_t>,
              "Style POD layout required across .so boundary");
static_assert(std::is_trivially_copyable_v<tv_fog_gl_style_t>,
              "Style POD must be trivially copyable");
static_assert(sizeof(tv_fog_gl_diag_record_t) == 40u,
              "tv_fog_gl_diag_record_t POD size must remain 40 bytes");
static_assert(std::is_standard_layout_v<tv_fog_gl_diag_record_t> &&
                  std::is_trivially_copyable_v<tv_fog_gl_diag_record_t>,
              "tv_fog_gl_diag_record_t must stay flat trivially-copyable POD");

} // extern "C"

namespace traverse::fog::gl {

constexpr uint32_t kCellFloatStride = 3u;
constexpr uint32_t kCapsuleFloatStride = 5u;

// One-time immutable numeric diagnostic sink (0 strings, 0 allocations on 60fps GL thread).
inline std::atomic<uint8_t> g_gl_sink_state{0u};
inline tv_fog_gl_log_sink_fn g_gl_sink_fn = nullptr;
inline void* g_gl_sink_ctx = nullptr;

inline void emit_gl_diag(
    tv_fog_gl_diag_event_t ev,
    uint32_t gl_error_code,
    uint64_t frame_us,
    uint32_t slot_index,
    uint32_t dropped_stale_frames,
    uint64_t generation_id
) noexcept {
    if (g_gl_sink_state.load(std::memory_order_acquire) != 2u) {
        return;
    }
    const tv_fog_gl_log_sink_fn fn = g_gl_sink_fn;
    if (fn == nullptr) {
        return;
    }
    tv_fog_gl_diag_record_t rec{};
    rec.struct_size = static_cast<uint32_t>(sizeof(tv_fog_gl_diag_record_t));
    rec.event_id = static_cast<uint32_t>(ev);
    rec.gl_error_code = gl_error_code;
    rec.slot_index = slot_index;
    rec.dropped_stale_frames = dropped_stale_frames;
    rec.frame_us = frame_us;
    rec.generation_id = generation_id;
    fn(&rec, g_gl_sink_ctx);
}

struct GeometrySnapshot {
    uint64_t generation_id{0u};
    uint64_t data_version{0u};
    double anchor_mercator_x{0.0};
    double anchor_mercator_y{0.0};
    double zoom{0.0};
    uint32_t culled_cell_count{0u};
    uint32_t culled_capsule_count{0u};
    uint32_t lod_mode{1u};
    uint32_t slot_index{0u};
    uint32_t stale_discarded_count{0u};
    bool dirty{true};
    std::vector<float> cells_xyr;
    std::vector<float> capsules;
};

inline bool mvp_matrices_differ(
    const std::array<float, 16>& a,
    const std::array<float, 16>& b
) noexcept {
    for (size_t i = 0; i < 16u; ++i) {
        if (std::abs(a[i] - b[i]) > 1e-6f) {
            return true;
        }
    }
    return false;
}

// Computes projectionMatrix * Translate(worldScale * anchorX, worldScale * anchorY, 0)
// * Scale(worldScale, worldScale, 1) in double precision before narrowing to float[16].
// Converts fog-prep's normalized Mercator [0, 1] coordinates and radii into MapLibre Native's
// Mercator world units [0, 512 * 2^zoom] while eliminating z14-z18 float32 jitter (#34 §3.3).
inline std::array<float, 16> make_anchored_mvp_f32(
    const std::array<double, 16>& proj,
    double anchor_x,
    double anchor_y,
    double zoom
) noexcept {
    const double world_scale = 512.0 * std::pow(2.0, zoom);
    const double world_anchor_x = world_scale * anchor_x;
    const double world_anchor_y = world_scale * anchor_y;

    std::array<double, 16> anchored{};
    for (int row = 0; row < 4; ++row) {
        anchored[0 + row] = proj[0 + row] * world_scale;
        anchored[4 + row] = proj[4 + row] * world_scale;
        anchored[8 + row] = proj[8 + row];
        anchored[12 + row] =
            proj[0 + row] * world_anchor_x +
            proj[4 + row] * world_anchor_y +
            proj[12 + row];
    }
    std::array<float, 16> out{};
    for (size_t i = 0; i < 16u; ++i) {
        out[i] = static_cast<float>(anchored[i]);
    }
    return out;
}

struct GeometryContentSignature {
    double anchor_mercator_x{0.0};
    double anchor_mercator_y{0.0};
    double zoom{0.0};
    uint32_t lod_mode{0u};
    uint32_t culled_cell_count{0u};
    uint32_t culled_capsule_count{0u};
    uint64_t data_version{0u};

    static GeometryContentSignature from(const GeometrySnapshot& snap) noexcept {
        return GeometryContentSignature{
            snap.anchor_mercator_x,
            snap.anchor_mercator_y,
            snap.zoom,
            snap.lod_mode,
            snap.culled_cell_count,
            snap.culled_capsule_count,
            snap.data_version
        };
    }

    bool differs_from(const GeometryContentSignature& other) const noexcept {
        return std::abs(anchor_mercator_x - other.anchor_mercator_x) > 1e-12 ||
               std::abs(anchor_mercator_y - other.anchor_mercator_y) > 1e-12 ||
               std::abs(zoom - other.zoom) > 1e-9 ||
               lod_mode != other.lod_mode ||
               culled_cell_count != other.culled_cell_count ||
               culled_capsule_count != other.culled_capsule_count ||
               data_version != other.data_version;
    }
};

// UAF-safe ref-counted state shared between Kotlin controller (via JNI handle)
// and MapLibre's render-thread CustomLayerHost (std::shared_ptr).
struct FogSharedState {
    std::mutex mutex;
    std::array<GeometrySnapshot, 2> double_buffer{};
    uint32_t active_read_index{0u};
    bool has_geometry{false};

    tv_fog_gl_style_t style{
        0.839216f, 0.862745f, 0.901961f, 0.780392f,
        0.78f, 0.25f, 0u, 0u
    };

    // Lifecycle & Pass 1 dirty invalidation counters (Gate 8 verification).
    bool force_pass1_redraw{true};
    bool resources_initialized{false};
    bool has_rendered_once{false};
    bool has_rendered_mvp{false};
    uint64_t last_rendered_generation{0u};
    GeometryContentSignature last_rendered_signature{};
    std::array<float, 16> last_rendered_mvp{};
    uint32_t mask_width{0u};
    uint32_t mask_height{0u};
    uint64_t pass1_render_count{0u};
    uint64_t pass1_skip_count{0u};
    uint64_t initialize_count{0u};
    uint64_t context_lost_count{0u};
    uint64_t style_reload_count{0u};
    uint64_t deinitialize_count{0u};
    uint64_t gl_error_count{0u};
    uint64_t last_frame_us{0u};
    uint32_t last_gl_error_code{0u};
    uint32_t last_slot_index{0u};
    uint32_t last_dropped_stale_frames{0u};

    bool upload_pod_geometry(const tv_fog_gl_geometry_view_t& view) noexcept {
        try {
            if (view.culled_cell_count > 0u && view.cell_vertices_xyr == nullptr) {
                return false;
            }
            if (view.culled_capsule_count > 0u && view.capsule_vertices == nullptr) {
                return false;
            }
            // Bounds guard against integer overflow on malicious/corrupt counts.
            constexpr uint32_t kMaxPrimitives = 2u * 1024u * 1024u;
            if (view.culled_cell_count > kMaxPrimitives ||
                view.culled_capsule_count > kMaxPrimitives) {
                return false;
            }

            std::lock_guard<std::mutex> lock(mutex);
            const uint32_t write_idx = 1u - active_read_index;
            auto& dst = double_buffer[write_idx];

            const size_t cell_floats = static_cast<size_t>(view.culled_cell_count) * kCellFloatStride;
            dst.cells_xyr.resize(cell_floats);
            if (cell_floats > 0u) {
                std::memcpy(dst.cells_xyr.data(), view.cell_vertices_xyr, cell_floats * sizeof(float));
            }

            const size_t cap_floats = static_cast<size_t>(view.culled_capsule_count) * kCapsuleFloatStride;
            dst.capsules.resize(cap_floats);
            if (cap_floats > 0u) {
                std::memcpy(dst.capsules.data(), view.capsule_vertices, cap_floats * sizeof(float));
            }

            dst.generation_id = view.generation_id;
            dst.data_version = view.data_version;
            dst.anchor_mercator_x = view.anchor_mercator_x;
            dst.anchor_mercator_y = view.anchor_mercator_y;
            dst.zoom = view.zoom;
            dst.culled_cell_count = view.culled_cell_count;
            dst.culled_capsule_count = view.culled_capsule_count;
            dst.lod_mode = view.lod_mode;
            dst.slot_index = view.slot_index;
            dst.stale_discarded_count = view.stale_discarded_count;
            dst.dirty = (view.dirty != 0u);
            last_slot_index = view.slot_index;
            last_dropped_stale_frames = view.stale_discarded_count;

            active_read_index = write_idx;
            has_geometry = true;
            return true;
        } catch (...) {
            return false;
        }
    }

    void update_style(const tv_fog_gl_style_t& next) noexcept {
        std::lock_guard<std::mutex> lock(mutex);
        style.tint_r = std::clamp(next.tint_r, 0.0f, 1.0f);
        style.tint_g = std::clamp(next.tint_g, 0.0f, 1.0f);
        style.tint_b = std::clamp(next.tint_b, 0.0f, 1.0f);
        style.tint_a = std::clamp(next.tint_a, 0.0f, 1.0f);
        style.opacity = std::clamp(next.opacity, 0.70f, 0.85f);
        style.edge_softness = std::clamp(next.edge_softness, 0.0f, 1.0f);
        style.budget_mode = next.budget_mode;
        // Continuous shimmer only permitted under interactive 60fps budget (mode 0).
        style.shimmer_enabled = (next.budget_mode == 0u && next.shimmer_enabled != 0u) ? 1u : 0u;
    }

    void notify_style_reload() noexcept {
        uint64_t gen = 0u;
        uint32_t slot = 0u;
        uint32_t stale = 0u;
        {
            std::lock_guard<std::mutex> lock(mutex);
            ++style_reload_count;
            force_pass1_redraw = true;
            has_rendered_mvp = false;
            gen = last_rendered_generation;
            slot = last_slot_index;
            stale = last_dropped_stale_frames;
        }
        emit_gl_diag(TV_FOG_GL_EV_STYLE_RELOAD, 0u, 0u, slot, stale, gen);
    }

    void notify_surface_recreate() noexcept {
        uint64_t gen = 0u;
        uint32_t slot = 0u;
        uint32_t stale = 0u;
        {
            std::lock_guard<std::mutex> lock(mutex);
            ++context_lost_count;
            resources_initialized = false;
            force_pass1_redraw = true;
            has_rendered_mvp = false;
            mask_width = 0u;
            mask_height = 0u;
            gen = last_rendered_generation;
            slot = last_slot_index;
            stale = last_dropped_stale_frames;
        }
        emit_gl_diag(TV_FOG_GL_EV_CONTEXT_LOST, 0u, 0u, slot, stale, gen);
    }

    // Evaluates whether Pass 1 needs to re-render half-res GL_R8 FBO, accounting for
    // viewport resize, data_version progression across skipped dirty frames, and camera MVP changes.
    bool evaluate_pass1_step(
        uint32_t viewport_w,
        uint32_t viewport_h,
        const std::array<float, 16>* anchored_mvp = nullptr
    ) noexcept {
        std::lock_guard<std::mutex> lock(mutex);
        const uint32_t half_w = std::max(1u, viewport_w / 2u);
        const uint32_t half_h = std::max(1u, viewport_h / 2u);
        const bool resized = (half_w != mask_width || half_h != mask_height);

        const auto& snap = double_buffer[active_read_index];
        const auto current_sig = GeometryContentSignature::from(snap);
        const bool content_changed =
            has_geometry && (!has_rendered_once || current_sig.differs_from(last_rendered_signature));
        const bool new_dirty_geom =
            has_geometry && snap.dirty &&
            (!has_rendered_once || snap.generation_id != last_rendered_generation);
        const bool mvp_changed =
            (anchored_mvp != nullptr) &&
            (!has_rendered_mvp || mvp_matrices_differ(last_rendered_mvp, *anchored_mvp));

        const bool needs_pass1 = !has_rendered_once || force_pass1_redraw || resized ||
                                 mvp_changed || content_changed || new_dirty_geom;

        if (!needs_pass1) {
            ++pass1_skip_count;
            return false;
        }

        mask_width = half_w;
        mask_height = half_h;
        force_pass1_redraw = false;
        has_rendered_once = true;
        if (has_geometry) {
            last_rendered_generation = snap.generation_id;
            last_rendered_signature = current_sig;
        }
        if (anchored_mvp != nullptr) {
            last_rendered_mvp = *anchored_mvp;
            has_rendered_mvp = true;
        }
        ++pass1_render_count;
        const uint64_t gen = has_geometry ? snap.generation_id : 0u;
        const uint32_t slot = has_geometry ? snap.slot_index : 0u;
        const uint32_t stale = has_geometry ? snap.stale_discarded_count : 0u;
        emit_gl_diag(TV_FOG_GL_EV_FRAME_PASS, 0u, 0u, slot, stale, gen);
        return true;
    }

    tv_fog_gl_lifecycle_stats_t snapshot_stats() noexcept {
        std::lock_guard<std::mutex> lock(mutex);
        return tv_fog_gl_lifecycle_stats_t{
            pass1_render_count,
            pass1_skip_count,
            initialize_count,
            context_lost_count,
            style_reload_count,
            deinitialize_count,
            mask_width,
            mask_height
        };
    }

    tv_fog_gl_diag_stats_t snapshot_diag_stats() noexcept {
        std::lock_guard<std::mutex> lock(mutex);
        return tv_fog_gl_diag_stats_t{
            gl_error_count,
            last_frame_us,
            last_gl_error_code,
            last_slot_index,
            last_dropped_stale_frames,
            0u
        };
    }

    void record_gl_metrics(uint64_t frame_us, uint32_t gl_err, uint32_t slot, uint32_t stale, uint64_t gen) noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex);
            last_frame_us = frame_us;
            last_slot_index = slot;
            last_dropped_stale_frames = stale;
            if (gl_err != 0u) {
                ++gl_error_count;
                last_gl_error_code = gl_err;
            }
        }
        emit_gl_diag(
            gl_err != 0u ? TV_FOG_GL_EV_GL_ERROR : TV_FOG_GL_EV_FRAME_PASS,
            gl_err,
            frame_us,
            slot,
            stale,
            gen);
    }
};

#if defined(__ANDROID__)
class GlFogRenderer {
public:
    explicit GlFogRenderer(std::shared_ptr<FogSharedState> state)
        : state_(std::move(state)), start_time_(std::chrono::steady_clock::now()) {}

    void initialize() noexcept {
        destroy_gl_objects();
        cell_program_ = link_program(kPass1CellVertexShader, kPass1CutoutFragmentShader);
        capsule_program_ = link_program(kPass1CapsuleVertexShader, kPass1CutoutFragmentShader);
        pass2_program_ = link_program(kPass2FullscreenVertexShader, kPass2CompositeFragmentShader);

        // Static 2-triangle billboard quad corners in [-1, 1]^2.
        static constexpr float kQuadCorners[12] = {
            -1.0f, -1.0f,  1.0f, -1.0f, -1.0f,  1.0f,
            -1.0f,  1.0f,  1.0f, -1.0f,  1.0f,  1.0f
        };
        glGenBuffers(1, &quad_vbo_);
        glBindBuffer(GL_ARRAY_BUFFER, quad_vbo_);
        glBufferData(GL_ARRAY_BUFFER, sizeof(kQuadCorners), kQuadCorners, GL_STATIC_DRAW);

        glGenBuffers(1, &instance_vbo_);
        glGenVertexArrays(1, &cell_vao_);
        glGenVertexArrays(1, &capsule_vao_);
        glGenVertexArrays(1, &fullscreen_vao_);

        // Configure Cell VAO (loc 0 = quad corner, loc 1 = instanced vec3 cell_xyr).
        glBindVertexArray(cell_vao_);
        glBindBuffer(GL_ARRAY_BUFFER, quad_vbo_);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
        glVertexAttribDivisor(0, 0);

        glBindBuffer(GL_ARRAY_BUFFER, instance_vbo_);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
        glVertexAttribDivisor(1, 1);

        // Configure Capsule VAO (loc 0 = quad corner, loc 1 = vec4 ab, loc 2 = float r).
        glBindVertexArray(capsule_vao_);
        glBindBuffer(GL_ARRAY_BUFFER, quad_vbo_);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
        glVertexAttribDivisor(0, 0);

        glBindBuffer(GL_ARRAY_BUFFER, instance_vbo_);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
        glVertexAttribDivisor(1, 1);
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 1, GL_FLOAT, GL_FALSE, 5 * sizeof(float),
                              reinterpret_cast<const void*>(4 * sizeof(float)));
        glVertexAttribDivisor(2, 1);

        glBindVertexArray(0);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        const uint32_t init_err = drain_gl_errors();

        if (state_) {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->resources_initialized = true;
            state_->force_pass1_redraw = true;
            ++state_->initialize_count;
            if (init_err != 0u) {
                ++state_->gl_error_count;
                state_->last_gl_error_code = init_err;
            }
        }
        emit_gl_diag(TV_FOG_GL_EV_INITIALIZE, init_err, 0u, 0u, 0u, 0u);
    }

    void context_lost() noexcept {
        // EGL context is already gone: zero handles WITHOUT calling glDelete* (#34 §3.3).
        cell_program_ = 0;
        capsule_program_ = 0;
        pass2_program_ = 0;
        r8_fbo_ = 0;
        r8_tex_ = 0;
        quad_vbo_ = 0;
        instance_vbo_ = 0;
        cell_vao_ = 0;
        capsule_vao_ = 0;
        fullscreen_vao_ = 0;
        fbo_w_ = 0;
        fbo_h_ = 0;

        if (state_) {
            state_->notify_surface_recreate();
        }
    }

    void deinitialize() noexcept {
        destroy_gl_objects();
        if (state_) {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->resources_initialized = false;
            state_->force_pass1_redraw = true;
            state_->has_rendered_mvp = false;
            ++state_->deinitialize_count;
        }
        emit_gl_diag(TV_FOG_GL_EV_DEINITIALIZE, 0u, 0u, 0u, 0u, 0u);
    }

    void render_passes(
        uint32_t viewport_w,
        uint32_t viewport_h,
        double zoom,
        const std::array<double, 16>& projection_matrix
    ) noexcept {
        if (!state_ || pass2_program_ == 0 || cell_program_ == 0 || capsule_program_ == 0) {
            return;
        }
        const auto frame_t0 = std::chrono::steady_clock::now();

        tv_fog_gl_style_t style_copy{};
        GeometrySnapshot geom_copy{};
        std::array<float, 16> anchored_mvp{};
        bool run_pass1 = false;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            style_copy = state_->style;
            if (style_copy.budget_mode == 2u) { // BACKGROUND_0FPS
                return;
            }
            const uint32_t half_w = std::max(1u, viewport_w / 2u);
            const uint32_t half_h = std::max(1u, viewport_h / 2u);
            const bool resized = (half_w != fbo_w_ || half_h != fbo_h_ || r8_tex_ == 0);
            const auto& active = state_->double_buffer[state_->active_read_index];
            const double effective_zoom = std::isfinite(zoom) ? zoom : active.zoom;
            anchored_mvp = make_anchored_mvp_f32(
                projection_matrix, active.anchor_mercator_x, active.anchor_mercator_y, effective_zoom
            );

            const bool mvp_changed =
                !state_->has_rendered_mvp ||
                mvp_matrices_differ(state_->last_rendered_mvp, anchored_mvp);
            const auto current_sig = GeometryContentSignature::from(active);
            const bool content_changed =
                state_->has_geometry &&
                (!state_->has_rendered_once || current_sig.differs_from(state_->last_rendered_signature));
            const bool new_dirty_geom =
                state_->has_geometry && active.dirty &&
                (!state_->has_rendered_once || active.generation_id != state_->last_rendered_generation);
            run_pass1 = !state_->has_rendered_once || state_->force_pass1_redraw || resized ||
                        mvp_changed || content_changed || new_dirty_geom;

            if (run_pass1) {
                geom_copy = active;
                state_->force_pass1_redraw = false;
                state_->has_rendered_once = true;
                state_->has_rendered_mvp = true;
                state_->last_rendered_mvp = anchored_mvp;
                state_->mask_width = half_w;
                state_->mask_height = half_h;
                if (state_->has_geometry) {
                    state_->last_rendered_generation = active.generation_id;
                    state_->last_rendered_signature = current_sig;
                }
                ++state_->pass1_render_count;
            } else {
                ++state_->pass1_skip_count;
            }
        }

        // Save MapLibre GL state before Pass 1 offscreen FBO draw.
        GLint prev_fbo = 0;
        GLint prev_viewport[4] = {0, 0, 0, 0};
        GLboolean prev_scissor = glIsEnabled(GL_SCISSOR_TEST);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prev_fbo);
        glGetIntegerv(GL_VIEWPORT, prev_viewport);

        if (run_pass1) {
            const uint32_t half_w = std::max(1u, viewport_w / 2u);
            const uint32_t half_h = std::max(1u, viewport_h / 2u);
            ensure_r8_fbo(half_w, half_h);

            glBindFramebuffer(GL_FRAMEBUFFER, r8_fbo_);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                glViewport(0, 0, static_cast<GLsizei>(half_w), static_cast<GLsizei>(half_h));
                glDisable(GL_SCISSOR_TEST);
                glDisable(GL_DEPTH_TEST);
                glDisable(GL_STENCIL_TEST);

                // Explicit full clear guarantees zero TBDR tile-memory load on Mali / PowerVR (#34 §4.1).
                glClearColor(1.0f, 0.0f, 0.0f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT);

                glEnable(GL_BLEND);
                glBlendEquation(GL_MIN);
                glBlendFunc(GL_ONE, GL_ONE);

                if (geom_copy.culled_cell_count > 0u && !geom_copy.cells_xyr.empty()) {
                    glUseProgram(cell_program_);
                    glUniformMatrix4fv(
                        glGetUniformLocation(cell_program_, "u_anchored_mvp"),
                        1, GL_FALSE, anchored_mvp.data()
                    );
                    glUniform1f(
                        glGetUniformLocation(cell_program_, "u_edge_softness"),
                        style_copy.edge_softness
                    );
                    glBindVertexArray(cell_vao_);
                    glBindBuffer(GL_ARRAY_BUFFER, instance_vbo_);
                    glBufferData(
                        GL_ARRAY_BUFFER,
                        static_cast<GLsizeiptr>(geom_copy.cells_xyr.size() * sizeof(float)),
                        geom_copy.cells_xyr.data(),
                        GL_STREAM_DRAW
                    );
                    glDrawArraysInstanced(
                        GL_TRIANGLES, 0, 6, static_cast<GLsizei>(geom_copy.culled_cell_count)
                    );
                }

                if (geom_copy.culled_capsule_count > 0u && !geom_copy.capsules.empty()) {
                    glUseProgram(capsule_program_);
                    glUniformMatrix4fv(
                        glGetUniformLocation(capsule_program_, "u_anchored_mvp"),
                        1, GL_FALSE, anchored_mvp.data()
                    );
                    glUniform1f(
                        glGetUniformLocation(capsule_program_, "u_edge_softness"),
                        style_copy.edge_softness
                    );
                    glBindVertexArray(capsule_vao_);
                    glBindBuffer(GL_ARRAY_BUFFER, instance_vbo_);
                    glBufferData(
                        GL_ARRAY_BUFFER,
                        static_cast<GLsizeiptr>(geom_copy.capsules.size() * sizeof(float)),
                        geom_copy.capsules.data(),
                        GL_STREAM_DRAW
                    );
                    glDrawArraysInstanced(
                        GL_TRIANGLES, 0, 6, static_cast<GLsizei>(geom_copy.culled_capsule_count)
                    );
                }

                glBlendEquation(GL_FUNC_ADD);
            }
            glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));
            glViewport(prev_viewport[0], prev_viewport[1], prev_viewport[2], prev_viewport[3]);
            if (prev_scissor) {
                glEnable(GL_SCISSOR_TEST);
            }
        }

        // Pass 2: Single fullscreen composite over roads & 3D fill-extrusion buildings.
        if (r8_tex_ != 0) {
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_STENCIL_TEST);
            glEnable(GL_BLEND);
            glBlendEquation(GL_FUNC_ADD);
            glBlendFuncSeparate(
                GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
                GL_ONE, GL_ONE_MINUS_SRC_ALPHA
            );

            glUseProgram(pass2_program_);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, r8_tex_);
            glUniform1i(glGetUniformLocation(pass2_program_, "u_r8_mask"), 0);
            glUniform4f(
                glGetUniformLocation(pass2_program_, "u_fog_tint_rgba"),
                style_copy.tint_r, style_copy.tint_g, style_copy.tint_b, style_copy.tint_a
            );
            glUniform1f(glGetUniformLocation(pass2_program_, "u_opacity"), style_copy.opacity);

            const bool animate = (style_copy.shimmer_enabled != 0u && style_copy.budget_mode == 0u);
            float shimmer_t = 0.0f;
            if (animate) {
                const auto now = std::chrono::steady_clock::now();
                shimmer_t = std::chrono::duration<float>(now - start_time_).count();
            }
            glUniform1f(glGetUniformLocation(pass2_program_, "u_shimmer_time"), shimmer_t);
            glUniform1f(
                glGetUniformLocation(pass2_program_, "u_shimmer_amplitude"),
                animate ? 0.025f : 0.0f
            );

            glBindVertexArray(fullscreen_vao_);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindVertexArray(0);
        }

        // Drain GL errors so no stale error leaks into MapLibre (#5114).
        const uint32_t gl_err = drain_gl_errors();
        const uint64_t frame_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - frame_t0)
                .count());
        state_->record_gl_metrics(
            frame_us,
            gl_err,
            geom_copy.slot_index,
            geom_copy.stale_discarded_count,
            geom_copy.generation_id);
    }

    bool execute_offscreen_pass1_only(
        uint32_t viewport_w,
        uint32_t viewport_h,
        double zoom,
        const std::array<double, 16>& projection_matrix
    ) noexcept {
        if (!state_ || cell_program_ == 0 || capsule_program_ == 0) {
            return false;
        }
        const uint64_t renders_before = state_->snapshot_stats().pass1_render_count;
        render_passes(viewport_w, viewport_h, zoom, projection_matrix);
        glFinish();
        const uint64_t renders_after = state_->snapshot_stats().pass1_render_count;
        return renders_after > renders_before && r8_tex_ != 0 && r8_fbo_ != 0;
    }

private:
    static GLuint compile_shader(GLenum type, const char* src) noexcept {
        GLuint shader = glCreateShader(type);
        if (shader == 0) {
            return 0;
        }
        glShaderSource(shader, 1, &src, nullptr);
        glCompileShader(shader);
        GLint ok = GL_FALSE;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (ok != GL_TRUE) {
            glDeleteShader(shader);
            return 0;
        }
        return shader;
    }

    static GLuint link_program(const char* vs_src, const char* fs_src) noexcept {
        GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
        GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
        if (vs == 0 || fs == 0) {
            if (vs != 0) glDeleteShader(vs);
            if (fs != 0) glDeleteShader(fs);
            return 0;
        }
        GLuint prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        glDeleteShader(vs);
        glDeleteShader(fs);
        GLint ok = GL_FALSE;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (ok != GL_TRUE) {
            glDeleteProgram(prog);
            return 0;
        }
        return prog;
    }

    void ensure_r8_fbo(uint32_t w, uint32_t h) noexcept {
        if (r8_fbo_ != 0 && r8_tex_ != 0 && fbo_w_ == w && fbo_h_ == h) {
            return;
        }
        if (r8_fbo_ != 0) {
            glDeleteFramebuffers(1, &r8_fbo_);
            r8_fbo_ = 0;
        }
        if (r8_tex_ != 0) {
            glDeleteTextures(1, &r8_tex_);
            r8_tex_ = 0;
        }
        glGenTextures(1, &r8_tex_);
        glBindTexture(GL_TEXTURE_2D, r8_tex_);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        glGenFramebuffers(1, &r8_fbo_);
        glBindFramebuffer(GL_FRAMEBUFFER, r8_fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, r8_tex_, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindTexture(GL_TEXTURE_2D, 0);

        fbo_w_ = w;
        fbo_h_ = h;
    }

    void destroy_gl_objects() noexcept {
        if (r8_fbo_ != 0) { glDeleteFramebuffers(1, &r8_fbo_); r8_fbo_ = 0; }
        if (r8_tex_ != 0) { glDeleteTextures(1, &r8_tex_); r8_tex_ = 0; }
        if (quad_vbo_ != 0) { glDeleteBuffers(1, &quad_vbo_); quad_vbo_ = 0; }
        if (instance_vbo_ != 0) { glDeleteBuffers(1, &instance_vbo_); instance_vbo_ = 0; }
        if (cell_vao_ != 0) { glDeleteVertexArrays(1, &cell_vao_); cell_vao_ = 0; }
        if (capsule_vao_ != 0) { glDeleteVertexArrays(1, &capsule_vao_); capsule_vao_ = 0; }
        if (fullscreen_vao_ != 0) { glDeleteVertexArrays(1, &fullscreen_vao_); fullscreen_vao_ = 0; }
        if (cell_program_ != 0) { glDeleteProgram(cell_program_); cell_program_ = 0; }
        if (capsule_program_ != 0) { glDeleteProgram(capsule_program_); capsule_program_ = 0; }
        if (pass2_program_ != 0) { glDeleteProgram(pass2_program_); pass2_program_ = 0; }
        fbo_w_ = 0;
        fbo_h_ = 0;
    }

    static uint32_t drain_gl_errors() noexcept {
        uint32_t first_err = 0u;
        for (GLenum err = glGetError(); err != GL_NO_ERROR; err = glGetError()) {
            if (first_err == 0u) {
                first_err = static_cast<uint32_t>(err);
            }
        }
        return first_err;
    }

    std::shared_ptr<FogSharedState> state_;
    std::chrono::steady_clock::time_point start_time_;
    GLuint cell_program_{0};
    GLuint capsule_program_{0};
    GLuint pass2_program_{0};
    GLuint r8_fbo_{0};
    GLuint r8_tex_{0};
    GLuint quad_vbo_{0};
    GLuint instance_vbo_{0};
    GLuint cell_vao_{0};
    GLuint capsule_vao_{0};
    GLuint fullscreen_vao_{0};
    uint32_t fbo_w_{0};
    uint32_t fbo_h_{0};
};

#if defined(TV_HAS_MAPLIBRE_PREFAB)
class FogCustomLayerHost final : public mln::style::CustomLayerHost {
public:
    explicit FogCustomLayerHost(std::shared_ptr<FogSharedState> state)
        : renderer_(std::move(state)) {}

    void initialize(const mln::style::CustomLayerInitParameters&) override {
        renderer_.initialize();
    }

    void render(const mln::style::CustomLayerRenderParameters& params) override {
        renderer_.render_passes(
            static_cast<uint32_t>(std::max(1.0, params.width)),
            static_cast<uint32_t>(std::max(1.0, params.height)),
            params.zoom,
            params.projectionMatrix
        );
    }

    void contextLost() override {
        renderer_.context_lost();
    }

    void deinitialize() override {
        renderer_.deinitialize();
    }

private:
    GlFogRenderer renderer_;
};
#endif // TV_HAS_MAPLIBRE_PREFAB
#endif // __ANDROID__

} // namespace traverse::fog::gl

extern "C" {

__attribute__((visibility("default")))
uint32_t tv_fog_gl_adapter_abi_version(void) {
    return 1u;
}

__attribute__((visibility("default")))
void* tv_fog_gl_state_create(void) {
    try {
        return new std::shared_ptr<traverse::fog::gl::FogSharedState>(
            std::make_shared<traverse::fog::gl::FogSharedState>()
        );
    } catch (...) {
        return nullptr;
    }
}

__attribute__((visibility("default")))
void tv_fog_gl_state_destroy(void* state_handle) {
    if (state_handle == nullptr) {
        return;
    }
    try {
        delete static_cast<std::shared_ptr<traverse::fog::gl::FogSharedState>*>(state_handle);
    } catch (...) {
        return;
    }
}

__attribute__((visibility("default")))
uint32_t tv_fog_gl_upload_geometry(void* state_handle, const tv_fog_gl_geometry_view_t* geom) {
    if (state_handle == nullptr || geom == nullptr) {
        return 0u;
    }
    auto* ptr = static_cast<std::shared_ptr<traverse::fog::gl::FogSharedState>*>(state_handle);
    return (*ptr && (*ptr)->upload_pod_geometry(*geom)) ? 1u : 0u;
}

__attribute__((visibility("default")))
void tv_fog_gl_update_style(void* state_handle, const tv_fog_gl_style_t* style) {
    if (state_handle == nullptr || style == nullptr) {
        return;
    }
    auto* ptr = static_cast<std::shared_ptr<traverse::fog::gl::FogSharedState>*>(state_handle);
    if (*ptr) {
        (*ptr)->update_style(*style);
    }
}

__attribute__((visibility("default")))
void tv_fog_gl_notify_style_reload(void* state_handle) {
    if (state_handle == nullptr) {
        return;
    }
    auto* ptr = static_cast<std::shared_ptr<traverse::fog::gl::FogSharedState>*>(state_handle);
    if (*ptr) {
        (*ptr)->notify_style_reload();
    }
}

__attribute__((visibility("default")))
void tv_fog_gl_notify_surface_recreate(void* state_handle) {
    if (state_handle == nullptr) {
        return;
    }
    auto* ptr = static_cast<std::shared_ptr<traverse::fog::gl::FogSharedState>*>(state_handle);
    if (*ptr) {
        (*ptr)->notify_surface_recreate();
    }
}

__attribute__((visibility("default")))
uint32_t tv_fog_gl_evaluate_pass1(void* state_handle, uint32_t viewport_w, uint32_t viewport_h) {
    if (state_handle == nullptr) {
        return 0u;
    }
    auto* ptr = static_cast<std::shared_ptr<traverse::fog::gl::FogSharedState>*>(state_handle);
    return (*ptr && (*ptr)->evaluate_pass1_step(viewport_w, viewport_h, nullptr)) ? 1u : 0u;
}

__attribute__((visibility("default")))
uint32_t tv_fog_gl_evaluate_pass1_mvp(
    void* state_handle,
    uint32_t viewport_w,
    uint32_t viewport_h,
    const float* anchored_mvp16
) {
    if (state_handle == nullptr) {
        return 0u;
    }
    auto* ptr = static_cast<std::shared_ptr<traverse::fog::gl::FogSharedState>*>(state_handle);
    if (!(*ptr)) {
        return 0u;
    }
    if (anchored_mvp16 != nullptr) {
        std::array<float, 16> mvp{};
        std::memcpy(mvp.data(), anchored_mvp16, sizeof(mvp));
        return (*ptr)->evaluate_pass1_step(viewport_w, viewport_h, &mvp) ? 1u : 0u;
    }
    return (*ptr)->evaluate_pass1_step(viewport_w, viewport_h, nullptr) ? 1u : 0u;
}

__attribute__((visibility("default")))
uint32_t tv_fog_gl_make_anchored_mvp(
    const double* proj16,
    double anchor_x,
    double anchor_y,
    double zoom,
    float* out_mvp16
) {
    if (proj16 == nullptr || out_mvp16 == nullptr ||
        !std::isfinite(anchor_x) || !std::isfinite(anchor_y) || !std::isfinite(zoom)) {
        return 0u;
    }
    std::array<double, 16> proj{};
    std::memcpy(proj.data(), proj16, sizeof(proj));
    const auto mvp = traverse::fog::gl::make_anchored_mvp_f32(proj, anchor_x, anchor_y, zoom);
    std::memcpy(out_mvp16, mvp.data(), sizeof(mvp));
    return 1u;
}

__attribute__((visibility("default")))
uint32_t tv_fog_gl_render_offscreen_pass1(
    void* state_handle,
    uint32_t viewport_w,
    uint32_t viewport_h,
    double min_lat,
    double max_lat,
    double min_lon,
    double max_lon
) {
    if (state_handle == nullptr || viewport_w == 0u || viewport_h == 0u ||
        !std::isfinite(min_lat) || !std::isfinite(max_lat) ||
        !std::isfinite(min_lon) || !std::isfinite(max_lon) ||
        min_lat > max_lat || min_lon > max_lon) {
        return 0u;
    }
#if defined(__ANDROID__)
    auto* ptr = static_cast<std::shared_ptr<traverse::fog::gl::FogSharedState>*>(state_handle);
    if (!(*ptr)) {
        return 0u;
    }

    // Save any caller EGL context so isolated offscreen rendering never disrupts another surface.
    const EGLDisplay prev_display = eglGetCurrentDisplay();
    const EGLSurface prev_draw = eglGetCurrentSurface(EGL_DRAW);
    const EGLSurface prev_read = eglGetCurrentSurface(EGL_READ);
    const EGLContext prev_ctx = eglGetCurrentContext();

    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr)) {
        return 0u;
    }

    const EGLint config_attribs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig config = nullptr;
    EGLint num_configs = 0;
    if (!eglChooseConfig(display, config_attribs, &config, 1, &num_configs) || num_configs < 1) {
        return 0u;
    }

    const EGLint pbuffer_attribs[] = {
        EGL_WIDTH, 1,
        EGL_HEIGHT, 1,
        EGL_NONE
    };
    EGLSurface surface = eglCreatePbufferSurface(display, config, pbuffer_attribs);
    const EGLint ctx_attribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 3,
        EGL_NONE
    };
    // EGL_NO_CONTEXT share guarantees zero shared GL textures/FBOs with the live MapLibre context.
    EGLContext ctx = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx_attribs);
    if (surface == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT) {
        if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface);
        if (ctx != EGL_NO_CONTEXT) eglDestroyContext(display, ctx);
        return 0u;
    }

    bool ok = false;
    if (eglMakeCurrent(display, surface, surface, ctx)) {
        double zoom = 14.0;
        {
            std::lock_guard<std::mutex> lock((*ptr)->mutex);
            const auto& active = (*ptr)->double_buffer[(*ptr)->active_read_index];
            zoom = std::isfinite(active.zoom) ? active.zoom : 14.0;
            (*ptr)->force_pass1_redraw = true;
        }
        const double world_scale = 512.0 * std::pow(2.0, zoom);
        auto merc_y = [](double lat_deg) {
            const double c = std::clamp(lat_deg, -85.05112878, 85.05112878);
            const double s = std::sin(c * (3.14159265358979323846 / 180.0));
            return 0.5 - std::log((1.0 + s) / (1.0 - s)) / (4.0 * 3.14159265358979323846);
        };
        const double min_x = ((min_lon + 180.0) / 360.0) * world_scale;
        const double max_x = ((max_lon + 180.0) / 360.0) * world_scale;
        const double y_n = merc_y(max_lat) * world_scale;
        const double y_s = merc_y(min_lat) * world_scale;
        const double min_y = std::min(y_n, y_s);
        const double max_y = std::max(y_n, y_s);
        const double half_w = std::max(1e-3, 0.5 * (max_x - min_x));
        const double half_h = std::max(1e-3, 0.5 * (max_y - min_y));
        const double cx = 0.5 * (min_x + max_x);
        const double cy = 0.5 * (min_y + max_y);

        const std::array<double, 16> ortho_proj = {
            1.0 / half_w, 0.0, 0.0, 0.0,
            0.0, -1.0 / half_h, 0.0, 0.0,
            0.0, 0.0, 1.0, 0.0,
            -cx / half_w, cy / half_h, 0.0, 1.0
        };

        traverse::fog::gl::GlFogRenderer isolated_renderer(*ptr);
        isolated_renderer.initialize();
        ok = isolated_renderer.execute_offscreen_pass1_only(viewport_w, viewport_h, zoom, ortho_proj);
        isolated_renderer.deinitialize();
    }

    if (prev_display != EGL_NO_DISPLAY && prev_ctx != EGL_NO_CONTEXT) {
        eglMakeCurrent(prev_display, prev_draw, prev_read, prev_ctx);
    } else {
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    eglDestroySurface(display, surface);
    eglDestroyContext(display, ctx);
    return ok ? 1u : 0u;
#else
    return 0u;
#endif
}

__attribute__((visibility("default")))
void tv_fog_gl_get_stats(void* state_handle, tv_fog_gl_lifecycle_stats_t* out_stats) {
    if (state_handle == nullptr || out_stats == nullptr) {
        return;
    }
    auto* ptr = static_cast<std::shared_ptr<traverse::fog::gl::FogSharedState>*>(state_handle);
    if (*ptr) {
        *out_stats = (*ptr)->snapshot_stats();
    }
}

__attribute__((visibility("default")))
uint32_t tv_fog_gl_register_log_sink(tv_fog_gl_log_sink_fn fn, void* ctx) {
    if (fn == nullptr) {
        return 0u;
    }
    uint8_t expected = 0u;
    if (!traverse::fog::gl::g_gl_sink_state.compare_exchange_strong(
            expected, 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
        return 0u;
    }
    traverse::fog::gl::g_gl_sink_fn = fn;
    traverse::fog::gl::g_gl_sink_ctx = ctx;
    traverse::fog::gl::g_gl_sink_state.store(2u, std::memory_order_release);
    return 1u;
}

__attribute__((visibility("default")))
void tv_fog_gl_get_diag_stats(void* state_handle, tv_fog_gl_diag_stats_t* out_stats) {
    if (state_handle == nullptr || out_stats == nullptr) {
        return;
    }
    auto* ptr = static_cast<std::shared_ptr<traverse::fog::gl::FogSharedState>*>(state_handle);
    if (*ptr) {
        *out_stats = (*ptr)->snapshot_diag_stats();
    }
}

#if defined(__ANDROID__)
JNIEXPORT jlong JNICALL
Java_com_traverse_mapfog_FogLayerNative_nativeCreateSharedState(JNIEnv*, jclass) {
    return reinterpret_cast<jlong>(tv_fog_gl_state_create());
}

JNIEXPORT void JNICALL
Java_com_traverse_mapfog_FogLayerNative_nativeDestroySharedState(JNIEnv*, jclass, jlong handle) {
    tv_fog_gl_state_destroy(reinterpret_cast<void*>(handle));
}

JNIEXPORT jlong JNICALL
Java_com_traverse_mapfog_FogLayerNative_nativeCreateCustomLayerHost(JNIEnv*, jclass, jlong handle) {
#if defined(TV_HAS_MAPLIBRE_PREFAB)
    if (handle == 0) {
        return 0;
    }
    try {
        auto* sp = reinterpret_cast<std::shared_ptr<traverse::fog::gl::FogSharedState>*>(handle);
        if (!(*sp)) {
            return 0;
        }
        auto* host = new traverse::fog::gl::FogCustomLayerHost(*sp);
        return reinterpret_cast<jlong>(host);
    } catch (...) {
        return 0;
    }
#else
    (void)handle;
    return 0;
#endif
}

JNIEXPORT jboolean JNICALL
Java_com_traverse_mapfog_FogLayerNative_nativeUploadGeometry(
    JNIEnv* env,
    jclass,
    jlong handle,
    jlong generation_id,
    jlong data_version,
    jdouble anchor_x,
    jdouble anchor_y,
    jdouble zoom,
    jint lod_mode,
    jboolean dirty,
    jobject cell_direct_buf,
    jint cell_count,
    jobject capsule_direct_buf,
    jint capsule_count
) {
    if (handle == 0 || cell_count < 0 || capsule_count < 0) {
        return JNI_FALSE;
    }
    try {
        const float* cell_ptr = nullptr;
        if (cell_count > 0) {
            if (cell_direct_buf == nullptr) {
                return JNI_FALSE;
            }
            const jlong cap = env->GetDirectBufferCapacity(cell_direct_buf);
            const jlong needed = static_cast<jlong>(cell_count) * 3LL * static_cast<jlong>(sizeof(float));
            if (cap < needed) {
                return JNI_FALSE;
            }
            cell_ptr = static_cast<const float*>(env->GetDirectBufferAddress(cell_direct_buf));
            if (cell_ptr == nullptr) {
                return JNI_FALSE;
            }
        }

        const float* capsule_ptr = nullptr;
        if (capsule_count > 0) {
            if (capsule_direct_buf == nullptr) {
                return JNI_FALSE;
            }
            const jlong cap = env->GetDirectBufferCapacity(capsule_direct_buf);
            const jlong needed = static_cast<jlong>(capsule_count) * 5LL * static_cast<jlong>(sizeof(float));
            if (cap < needed) {
                return JNI_FALSE;
            }
            capsule_ptr = static_cast<const float*>(env->GetDirectBufferAddress(capsule_direct_buf));
            if (capsule_ptr == nullptr) {
                return JNI_FALSE;
            }
        }

        tv_fog_gl_geometry_view_t view{};
        view.generation_id = static_cast<uint64_t>(generation_id);
        view.data_version = static_cast<uint64_t>(data_version);
        view.anchor_mercator_x = static_cast<double>(anchor_x);
        view.anchor_mercator_y = static_cast<double>(anchor_y);
        view.zoom = static_cast<double>(zoom);
        view.cell_vertices_xyr = cell_ptr;
        view.capsule_vertices = capsule_ptr;
        view.culled_cell_count = static_cast<uint32_t>(cell_count);
        view.culled_capsule_count = static_cast<uint32_t>(capsule_count);
        view.lod_mode = static_cast<uint32_t>(lod_mode);
        view.dirty = (dirty == JNI_TRUE) ? 1u : 0u;

        return tv_fog_gl_upload_geometry(reinterpret_cast<void*>(handle), &view) ? JNI_TRUE : JNI_FALSE;
    } catch (...) {
        return JNI_FALSE;
    }
}

JNIEXPORT void JNICALL
Java_com_traverse_mapfog_FogLayerNative_nativeUpdateStyle(
    JNIEnv*,
    jclass,
    jlong handle,
    jfloat r,
    jfloat g,
    jfloat b,
    jfloat a,
    jfloat opacity,
    jfloat edge_softness,
    jboolean shimmer_enabled,
    jint budget_mode
) {
    if (handle == 0) {
        return;
    }
    tv_fog_gl_style_t style{
        static_cast<float>(r),
        static_cast<float>(g),
        static_cast<float>(b),
        static_cast<float>(a),
        static_cast<float>(opacity),
        static_cast<float>(edge_softness),
        (shimmer_enabled == JNI_TRUE) ? 1u : 0u,
        static_cast<uint32_t>(std::max(0, static_cast<int>(budget_mode)))
    };
    tv_fog_gl_update_style(reinterpret_cast<void*>(handle), &style);
}

JNIEXPORT void JNICALL
Java_com_traverse_mapfog_FogLayerNative_nativeNotifyStyleReload(JNIEnv*, jclass, jlong handle) {
    tv_fog_gl_notify_style_reload(reinterpret_cast<void*>(handle));
}

JNIEXPORT void JNICALL
Java_com_traverse_mapfog_FogLayerNative_nativeNotifySurfaceRecreate(JNIEnv*, jclass, jlong handle) {
    tv_fog_gl_notify_surface_recreate(reinterpret_cast<void*>(handle));
}

JNIEXPORT jboolean JNICALL
Java_com_traverse_mapfog_FogLayerNative_nativeRenderOffscreenPass1(
    JNIEnv*,
    jclass,
    jlong handle,
    jint viewport_w,
    jint viewport_h,
    jdouble min_lat,
    jdouble max_lat,
    jdouble min_lon,
    jdouble max_lon
) {
    if (handle == 0 || viewport_w <= 0 || viewport_h <= 0) {
        return JNI_FALSE;
    }
    return tv_fog_gl_render_offscreen_pass1(
        reinterpret_cast<void*>(handle),
        static_cast<uint32_t>(viewport_w),
        static_cast<uint32_t>(viewport_h),
        static_cast<double>(min_lat),
        static_cast<double>(max_lat),
        static_cast<double>(min_lon),
        static_cast<double>(max_lon)
    ) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jlongArray JNICALL
Java_com_traverse_mapfog_FogLayerNative_nativeGetLifecycleStats(JNIEnv* env, jclass, jlong handle) {
    tv_fog_gl_lifecycle_stats_t stats{};
    tv_fog_gl_get_stats(reinterpret_cast<void*>(handle), &stats);
    jlong values[6] = {
        static_cast<jlong>(stats.pass1_render_count),
        static_cast<jlong>(stats.pass1_skip_count),
        static_cast<jlong>(stats.initialize_count),
        static_cast<jlong>(stats.context_lost_count),
        static_cast<jlong>(stats.style_reload_count),
        static_cast<jlong>(stats.deinitialize_count)
    };
    jlongArray arr = env->NewLongArray(6);
    if (arr != nullptr) {
        env->SetLongArrayRegion(arr, 0, 6, values);
    }
    return arr;
}
#endif // __ANDROID__

} // extern "C"
