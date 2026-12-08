#include "tv_fog_core.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#define REQUIRE(cond, msg)                                                   \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__,   \
                         (msg));                                             \
            return EXIT_FAILURE;                                             \
        }                                                                    \
    } while (0)

namespace {

// Deterministic synthetic dataset inside allowlisted Berlin Tiergarten bbox:
// lat in [52.500, 52.530], lon in [13.330, 13.390].
constexpr double kMinLat = 52.500;
constexpr double kMaxLat = 52.530;
constexpr double kMinLon = 13.330;
constexpr double kMaxLon = 13.390;

std::vector<tv_fog_cell_input_t> generate_synthetic_cells(size_t count) {
    std::vector<tv_fog_cell_input_t> cells;
    cells.reserve(count);
    const size_t cols = 200u;
    const size_t rows = count / cols;
    const double d_lat = (kMaxLat - kMinLat) / static_cast<double>(rows);
    const double d_lon = (kMaxLon - kMinLon) / static_cast<double>(cols);

    for (size_t r = 0; r < rows; ++r) {
        for (size_t c = 0; c < cols; ++c) {
            const size_t idx = r * cols + c;
            // Group into ~20x20 Res 7 parent buckets (400 buckets, 100 cells each).
            const uint64_t bucket_row = r / 10u;
            const uint64_t bucket_col = c / 10u;
            const uint64_t parent_id = 0x871f1d4800000000ULL | (bucket_row << 8u) | bucket_col;
            cells.push_back(tv_fog_cell_input_t{
                0x8a1f1d4800000000ULL + static_cast<uint64_t>(idx),
                parent_id,
                kMinLat + (static_cast<double>(r) + 0.5) * d_lat,
                kMinLon + (static_cast<double>(c) + 0.5) * d_lon,
                76.0f,
                0u
            });
        }
    }
    return cells;
}

std::vector<tv_fog_corridor_point_t> generate_synthetic_corridor_points(size_t count) {
    std::vector<tv_fog_corridor_point_t> pts;
    pts.reserve(count);

    // 500 synthetic strips x 1,000 points each across the Berlin Tiergarten bbox
    // simulating dense 1Hz GPS recordings (~4 m spacing).
    const size_t strips = 500u;
    const size_t pts_per_strip = count / strips;
    for (size_t s = 0; s < strips; ++s) {
        const double t_strip = static_cast<double>(s) / static_cast<double>(strips);
        const double base_lat = kMinLat + t_strip * (kMaxLat - kMinLat);
        for (size_t p = 0; p < pts_per_strip; ++p) {
            const double t_pt = static_cast<double>(p) / static_cast<double>(pts_per_strip - 1u);
            const double wave = 0.0004 * std::sin(t_pt * 12.56637);
            const double lat = std::clamp(base_lat + wave, kMinLat, kMaxLat);
            const double lon = kMinLon + t_pt * (kMaxLon - kMinLon);
            pts.push_back(tv_fog_corridor_point_t{
                lat,
                lon,
                50.0f,
                (p == 0u) ? 1u : 0u
            });
        }
    }
    return pts;
}

} // namespace

int run_fog_stress() {
    tv_fog_prep_t* prep = nullptr;
    REQUIRE(tv_fog_prep_create(&prep) == TV_FOG_OK && prep != nullptr, "tv_fog_prep_create failed");

    const auto cells = generate_synthetic_cells(40000u);
    const auto points = generate_synthetic_corridor_points(500000u);
    REQUIRE(cells.size() == 40000u, "Expected 40,000 synthetic cells");
    REQUIRE(points.size() == 500000u, "Expected 500,000 synthetic corridor points");

    REQUIRE(tv_fog_prep_set_explored_cells(prep, cells.data(), cells.size()) == TV_FOG_OK,
            "Failed to load 40K cells");
    REQUIRE(tv_fog_prep_set_corridors(prep, points.data(), points.size()) == TV_FOG_OK,
            "Failed to load 500K corridor points");

    // 1. T-4 Benchmark: 40 interactive pan/zoom viewports at pitch 60 deg (z13..z15).
    std::vector<double> prep_times_ms;
    prep_times_ms.reserve(40u);

    for (uint64_t i = 0; i < 40u; ++i) {
        const uint64_t row_idx = i / 8u;
        const double pan_x = static_cast<double>(i % 8u) * 0.005;
        const double pan_y = static_cast<double>(row_idx) * 0.004;
        const double min_lat = kMinLat + pan_y;
        const double max_lat = std::min(kMaxLat, min_lat + 0.010);
        const double min_lon = kMinLon + pan_x;
        const double max_lon = std::min(kMaxLon, min_lon + 0.016);

        tv_fog_viewport_t vp{
            min_lat, max_lat, min_lon, max_lon,
            13.5 + static_cast<double>(i % 3u) * 0.5,
            60.0f,
            0.15f,
            i + 1u
        };

        tv_fog_geometry_t geom{};
        const auto t0 = std::chrono::steady_clock::now();
        REQUIRE(tv_fog_prep_prepare_sync(prep, &vp, &geom) == TV_FOG_OK,
                "prepare_sync failed during 40K/500K benchmark");
        const auto t1 = std::chrono::steady_clock::now();

        const double ms =
            static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()) /
            1000.0;
        prep_times_ms.push_back(ms);

        REQUIRE(geom.lod_mode == TV_FOG_LOD_DETAIL, "Expected DETAIL LOD at z13.5..z14.5");
        REQUIRE(geom.culled_cell_count > 0u && geom.culled_cell_count < 40000u,
                "Frustum culling must select a strict non-empty subset of 40K cells");
        REQUIRE(geom.culled_capsule_count > 0u, "Expected culled corridor capsules");
        REQUIRE(geom.dirty == 1u, "Distinct pan viewport must be dirty");

        // Verify sample vertices are finite camera-relative floats.
        for (uint32_t k = 0; k < std::min<uint32_t>(geom.culled_cell_count, 32u); ++k) {
            const float x = geom.cell_vertices_xyr[k * TV_FOG_CELL_FLOAT_STRIDE + 0u];
            const float y = geom.cell_vertices_xyr[k * TV_FOG_CELL_FLOAT_STRIDE + 1u];
            const float r = geom.cell_vertices_xyr[k * TV_FOG_CELL_FLOAT_STRIDE + 2u];
            REQUIRE(std::isfinite(x) && std::isfinite(y) && std::isfinite(r) && r > 0.0f,
                    "Cell vertex buffer contains non-finite or non-positive radius");
        }
        tv_fog_prep_release_buffer(prep, &geom);
    }

    std::sort(prep_times_ms.begin(), prep_times_ms.end());
    const double p50_ms = prep_times_ms[prep_times_ms.size() / 2u];
    const size_t p95_idx = (prep_times_ms.size() * 95u) / 100u;
    const double p95_ms = prep_times_ms[std::min(p95_idx, prep_times_ms.size() - 1u)];
    const double max_ms = prep_times_ms.back();

    std::printf(
        "T-4 stress benchmark (40K cells + 500K points, pitch 60 deg): p50=%.3f ms, p95=%.3f ms, max=%.3f ms\n",
        p50_ms, p95_ms, max_ms
    );
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    const bool under_sanitizer = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
    const bool under_sanitizer = true;
#else
    const bool under_sanitizer = false;
#endif
#else
    const bool under_sanitizer = false;
#endif
    if (!under_sanitizer) {
        REQUIRE(p95_ms <= 8.0, "T-4 benchmark p95 exceeded 8.0 ms budget");
    }

    // 2. Zoom LOD check: z8 clusters vs z14 detail.
    tv_fog_viewport_t vp_z8{kMinLat, kMaxLat, kMinLon, kMaxLon, 8.0, 0.0f, 0.10f, 100u};
    tv_fog_geometry_t geom_z8{};
    REQUIRE(tv_fog_prep_prepare_sync(prep, &vp_z8, &geom_z8) == TV_FOG_OK, "z8 prepare_sync failed");
    REQUIRE(geom_z8.lod_mode == TV_FOG_LOD_CLUSTERS, "Expected LOD_CLUSTERS at z8");
    REQUIRE(geom_z8.culled_cell_count == 400u, "Expected 400 aggregated Res 7 parent clusters");
    REQUIRE(geom_z8.culled_capsule_count == 0u, "Expected 0 capsules in LOD_CLUSTERS");
    tv_fog_prep_release_buffer(prep, &geom_z8);

    // 3. Hypothesis 1: 500 rapid submit_viewport + concurrent GPU acquire/release race stress test.
    // First pin one buffer across 50 submissions to verify explicit refcount prevents overwrite.
    tv_fog_viewport_t vp_pin{52.505, 52.515, 13.340, 13.360, 14.0, 60.0f, 0.15f, 1000u};
    REQUIRE(tv_fog_prep_submit_viewport(prep, &vp_pin) == TV_FOG_OK, "Initial pin submit failed");
    tv_fog_geometry_t pinned{};
    REQUIRE(tv_fog_prep_wait_latest(prep, 1000u, 3000u, &pinned) == TV_FOG_OK, "Initial pin wait failed");
    const uint32_t pinned_count = pinned.culled_cell_count;
    const float pinned_first_x = pinned_count > 0u ? pinned.cell_vertices_xyr[0] : 0.0f;

    for (uint64_t g = 1001u; g <= 1050u; ++g) {
        tv_fog_viewport_t vp{
            52.510 + static_cast<double>(g % 5u) * 0.001,
            52.525,
            13.350,
            13.385,
            13.5,
            60.0f,
            0.15f,
            g
        };
        REQUIRE(tv_fog_prep_submit_viewport(prep, &vp) == TV_FOG_OK, "Pin stress submit failed");
    }
    tv_fog_geometry_t after_pin{};
    REQUIRE(tv_fog_prep_wait_latest(prep, 1050u, 3000u, &after_pin) == TV_FOG_OK,
            "Pin stress wait_latest failed");
    REQUIRE(pinned.generation_id == 1000u && pinned.culled_cell_count == pinned_count,
            "Pinned buffer metadata was mutated while refcount > 0");
    if (pinned_count > 0u) {
        REQUIRE(pinned.cell_vertices_xyr[0] == pinned_first_x,
                "Pinned buffer vertex memory was overwritten while refcount > 0");
    }
    REQUIRE(after_pin.slot_index != pinned.slot_index,
            "Worker reused a slot with active refcount > 0");
    tv_fog_prep_release_buffer(prep, &after_pin);
    tv_fog_prep_release_buffer(prep, &pinned);

    // Now run 500 concurrent rapid submissions alongside a tight GPU reader thread.
    std::atomic<bool> stop_reader{false};
    std::atomic<bool> reader_error{false};
    std::atomic<uint64_t> acquired_frames{0u};

    std::thread gpu_reader([&]() {
        uint64_t last_gen = 0u;
        while (!stop_reader.load(std::memory_order_acquire)) {
            tv_fog_geometry_t frame{};
            const tv_fog_status_t st = tv_fog_prep_acquire_latest(prep, &frame);
            if (st == TV_FOG_OK) {
                if (frame.generation_id < last_gen) {
                    reader_error.store(true, std::memory_order_release);
                }
                last_gen = frame.generation_id;
                for (uint32_t k = 0; k < frame.culled_cell_count; ++k) {
                    const float x = frame.cell_vertices_xyr[k * TV_FOG_CELL_FLOAT_STRIDE + 0u];
                    const float y = frame.cell_vertices_xyr[k * TV_FOG_CELL_FLOAT_STRIDE + 1u];
                    const float r = frame.cell_vertices_xyr[k * TV_FOG_CELL_FLOAT_STRIDE + 2u];
                    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(r)) {
                        reader_error.store(true, std::memory_order_release);
                        break;
                    }
                }
                for (uint32_t k = 0; k < std::min<uint32_t>(frame.culled_capsule_count, 256u); ++k) {
                    const float r = frame.capsule_vertices[k * TV_FOG_CAPSULE_FLOAT_STRIDE + 4u];
                    if (!std::isfinite(r) || r <= 0.0f) {
                        reader_error.store(true, std::memory_order_release);
                        break;
                    }
                }
                acquired_frames.fetch_add(1u, std::memory_order_relaxed);
                tv_fog_prep_release_buffer(prep, &frame);
            } else if (st != TV_FOG_ERR_NO_BUFFER_READY) {
                reader_error.store(true, std::memory_order_release);
            }
        }
    });

    constexpr uint64_t kStartGen = 2000u;
    constexpr uint64_t kRapidCount = 500u;
    for (uint64_t i = 0; i < kRapidCount; ++i) {
        const double offset = static_cast<double>(i % 15u) * 0.001;
        tv_fog_viewport_t vp{
            kMinLat + offset,
            std::min(kMaxLat, kMinLat + offset + 0.012),
            kMinLon + offset,
            std::min(kMaxLon, kMinLon + offset + 0.020),
            (i % 10u == 0u) ? 8.5 : 14.0,
            60.0f,
            0.15f,
            kStartGen + i
        };
        REQUIRE(tv_fog_prep_submit_viewport(prep, &vp) == TV_FOG_OK,
                "Rapid submit_viewport failed");
    }

    tv_fog_geometry_t final_frame{};
    REQUIRE(tv_fog_prep_wait_latest(prep, kStartGen + kRapidCount - 1u, 5000u, &final_frame) == TV_FOG_OK,
            "Worker did not converge to final generation after 500 rapid submissions");

    stop_reader.store(true, std::memory_order_release);
    gpu_reader.join();

    REQUIRE(!reader_error.load(std::memory_order_acquire),
            "Concurrent GPU reader detected non-monotonic generation or corrupt vertex memory");
    REQUIRE(final_frame.generation_id == kStartGen + kRapidCount - 1u,
            "Final frame generation mismatch");
    REQUIRE(final_frame.stale_discarded_count > 0u,
            "Expected worker to discard stale intermediate viewports during 500 rapid submissions");

    std::printf(
        "Concurrent race stress (500 rapid submits): PASS (acquired=%llu, stale_discarded=%u, final_gen=%llu)\n",
        static_cast<unsigned long long>(acquired_frames.load()),
        final_frame.stale_discarded_count,
        static_cast<unsigned long long>(final_frame.generation_id)
    );

    tv_fog_prep_release_buffer(prep, &final_frame);
    tv_fog_prep_destroy(prep);
    return EXIT_SUCCESS;
}

int main() {
    try {
        return run_fog_stress();
    } catch (...) {
        std::fprintf(stderr, "fog_prep_stress_test: uncaught exception\n");
        return EXIT_FAILURE;
    }
}
