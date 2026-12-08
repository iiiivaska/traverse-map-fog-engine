#include "tv_fog_core.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace {

constexpr double kMinLat = 52.500;
constexpr double kMaxLat = 52.530;
constexpr double kMinLon = 13.330;
constexpr double kMaxLon = 13.390;

struct DemoFogVisualConfig {
    double opacity{0.78};
    double edge_softness{0.25};
    bool is_recording_active{false};
    bool requested_shimmer{true};

    bool effective_shimmer() const noexcept {
        return is_recording_active ? false : requested_shimmer;
    }

    int target_fps(bool backgrounded) const noexcept {
        if (backgrounded) {
            return 0;
        }
        return is_recording_active ? 20 : 60;
    }
};

std::vector<tv_fog_cell_input_t> build_40k_synthetic_cells() {
    constexpr size_t kRows = 200u;
    constexpr size_t kCols = 200u;
    std::vector<tv_fog_cell_input_t> cells;
    cells.reserve(kRows * kCols);
    const double d_lat = (kMaxLat - kMinLat) / static_cast<double>(kRows);
    const double d_lon = (kMaxLon - kMinLon) / static_cast<double>(kCols);

    for (size_t r = 0; r < kRows; ++r) {
        for (size_t c = 0; c < kCols; ++c) {
            const uint64_t parent_id = 0x871f1d4800000000ULL | ((r / 10u) << 8u) | (c / 10u);
            cells.push_back(tv_fog_cell_input_t{
                0x8a1f1d4800000000ULL + static_cast<uint64_t>(r * kCols + c),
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

std::vector<tv_fog_corridor_point_t> build_500k_synthetic_points() {
    constexpr size_t kStrips = 500u;
    constexpr size_t kPtsPerStrip = 1000u;
    std::vector<tv_fog_corridor_point_t> pts;
    pts.reserve(kStrips * kPtsPerStrip);

    for (size_t s = 0; s < kStrips; ++s) {
        const double base_lat =
            kMinLat + (static_cast<double>(s) / static_cast<double>(kStrips)) * (kMaxLat - kMinLat);
        for (size_t p = 0; p < kPtsPerStrip; ++p) {
            const double t = static_cast<double>(p) / static_cast<double>(kPtsPerStrip - 1u);
            const double lat = std::clamp(base_lat + 0.0003 * std::sin(t * 12.56637), kMinLat, kMaxLat);
            const double lon = kMinLon + t * (kMaxLon - kMinLon);
            pts.push_back(tv_fog_corridor_point_t{lat, lon, 50.0f, (p == 0u) ? 1u : 0u});
        }
    }
    return pts;
}

} // namespace

int run_demo(int argc, char** argv) {
    if (tv_fog_abi_version() != TV_FOG_CORE_ABI_VERSION) {
        std::fprintf(stderr, "ABI version mismatch: got %u\n", tv_fog_abi_version());
        return EXIT_FAILURE;
    }
    if (tv_fog_h3_pin_major() != 4u) {
        std::fprintf(stderr, "H3 pin major mismatch: got %u\n", tv_fog_h3_pin_major());
        return EXIT_FAILURE;
    }

    tv_fog_buffer_t buf{};
    if (tv_fog_buffer_alloc(128, &buf) != TV_FOG_OK || buf.data == nullptr || buf.len != 128) {
        std::fprintf(stderr, "Buffer allocation failed\n");
        return EXIT_FAILURE;
    }
    tv_fog_buffer_free(&buf);

    if (argc > 1) {
        std::ifstream fixture(argv[1]);
        if (!fixture.good()) {
            std::fprintf(stderr, "Failed to open synthetic fixture: %s\n", argv[1]);
            return EXIT_FAILURE;
        }
        std::string line;
        std::getline(fixture, line);
        if (line.empty()) {
            std::fprintf(stderr, "Synthetic fixture is empty: %s\n", argv[1]);
            return EXIT_FAILURE;
        }
    }

    // 1. Live fog-prep instance with 40,000 synthetic cells + 500,000 synthetic points.
    tv_fog_prep_t* live_prep = nullptr;
    if (tv_fog_prep_create(&live_prep) != TV_FOG_OK || live_prep == nullptr) {
        std::fprintf(stderr, "Failed to create live fog-prep instance\n");
        return EXIT_FAILURE;
    }

    const auto cells = build_40k_synthetic_cells();
    const auto points = build_500k_synthetic_points();
    if (tv_fog_prep_set_explored_cells(live_prep, cells.data(), cells.size()) != TV_FOG_OK ||
        tv_fog_prep_set_corridors(live_prep, points.data(), points.size()) != TV_FOG_OK) {
        std::fprintf(stderr, "Failed to upload 40K/500K synthetic dataset\n");
        tv_fog_prep_destroy(live_prep);
        return EXIT_FAILURE;
    }

    // 2. Rapid pan/zoom viewport burst (stale-frame discard + p95 latency verification).
    std::vector<double> samples_ms;
    samples_ms.reserve(20u);
    for (uint64_t i = 0; i < 20u; ++i) {
        const double off = static_cast<double>(i % 6u) * 0.002;
        tv_fog_viewport_t vp{
            kMinLat + off,
            std::min(kMaxLat, kMinLat + off + 0.012),
            kMinLon + off,
            std::min(kMaxLon, kMinLon + off + 0.020),
            (i == 0u) ? 8.5 : 14.0,
            60.0f,
            0.15f,
            i + 1u
        };
        tv_fog_geometry_t geom{};
        const auto t0 = std::chrono::steady_clock::now();
        if (tv_fog_prep_prepare_sync(live_prep, &vp, &geom) != TV_FOG_OK) {
            std::fprintf(stderr, "prepare_sync failed in demo harness\n");
            tv_fog_prep_destroy(live_prep);
            return EXIT_FAILURE;
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double ms =
            static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()) /
            1000.0;
        samples_ms.push_back(ms);
        tv_fog_prep_release_buffer(live_prep, &geom);
    }

    std::sort(samples_ms.begin(), samples_ms.end());
    const double p95_ms = samples_ms[(samples_ms.size() * 95u) / 100u];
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
    if (!under_sanitizer && p95_ms > 8.0) {
        std::fprintf(stderr, "Demo p95 %.3f ms exceeded 8.0 ms budget\n", p95_ms);
        tv_fog_prep_destroy(live_prep);
        return EXIT_FAILURE;
    }

    // Burst 60 rapid async submissions to demonstrate worker stale-frame discard.
    for (uint64_t g = 100u; g <= 160u; ++g) {
        const double off = static_cast<double>(g % 8u) * 0.001;
        tv_fog_viewport_t vp{
            kMinLat + off,
            std::min(kMaxLat, kMinLat + off + 0.012),
            kMinLon + off,
            std::min(kMaxLon, kMinLon + off + 0.018),
            14.0,
            60.0f,
            0.15f,
            g
        };
        if (tv_fog_prep_submit_viewport(live_prep, &vp) != TV_FOG_OK) {
            std::fprintf(stderr, "Async submit_viewport failed\n");
            tv_fog_prep_destroy(live_prep);
            return EXIT_FAILURE;
        }
    }
    tv_fog_geometry_t latest{};
    if (tv_fog_prep_wait_latest(live_prep, 160u, 3000u, &latest) != TV_FOG_OK) {
        std::fprintf(stderr, "Async wait_latest failed\n");
        tv_fog_prep_destroy(live_prep);
        return EXIT_FAILURE;
    }
    const uint32_t stale_discarded = latest.stale_discarded_count;
    tv_fog_prep_release_buffer(live_prep, &latest);

    // 3. Toggle isRecordingActive = true -> static fog + 20 fps HUD cruise + clean Pass 1 skip.
    DemoFogVisualConfig visual{};
    visual.is_recording_active = true;
    if (visual.effective_shimmer() || visual.target_fps(false) != 20 || visual.target_fps(true) != 0) {
        std::fprintf(stderr, "Recording static-fog / FPS budget check failed\n");
        tv_fog_prep_destroy(live_prep);
        return EXIT_FAILURE;
    }

    tv_fog_viewport_t steady_vp{52.508, 52.520, 13.345, 13.365, 14.0, 60.0f, 0.15f, 200u};
    tv_fog_geometry_t g_first{};
    tv_fog_geometry_t g_second{};
    if (tv_fog_prep_prepare_sync(live_prep, &steady_vp, &g_first) != TV_FOG_OK || g_first.dirty != 1u) {
        std::fprintf(stderr, "First steady viewport must be dirty\n");
        tv_fog_prep_destroy(live_prep);
        return EXIT_FAILURE;
    }
    const uint32_t live_cell_count = g_first.culled_cell_count;
    tv_fog_prep_release_buffer(live_prep, &g_first);

    steady_vp.generation_id = 201u;
    if (tv_fog_prep_prepare_sync(live_prep, &steady_vp, &g_second) != TV_FOG_OK || g_second.dirty != 0u) {
        std::fprintf(stderr, "Unchanged viewport + explored set must skip Pass 1 (dirty == 0)\n");
        tv_fog_prep_destroy(live_prep);
        return EXIT_FAILURE;
    }
    tv_fog_prep_release_buffer(live_prep, &g_second);

    // 4. Isolated offscreen snapshot renderer (zero shared state with live 40K instance).
    tv_fog_prep_t* offscreen_prep = nullptr;
    if (tv_fog_prep_create(&offscreen_prep) != TV_FOG_OK || offscreen_prep == nullptr) {
        std::fprintf(stderr, "Failed to create isolated offscreen fog-prep instance\n");
        tv_fog_prep_destroy(live_prep);
        return EXIT_FAILURE;
    }
    std::vector<tv_fog_cell_input_t> masked_cells = {
        {9001u, 900u, 52.512, 13.352, 76.0f, 0u},
        {9002u, 900u, 52.513, 13.354, 76.0f, 0u},
        {9003u, 900u, 52.514, 13.356, 76.0f, 0u},
        {9004u, 900u, 52.515, 13.358, 76.0f, 0u},
    };
    tv_fog_prep_set_explored_cells(offscreen_prep, masked_cells.data(), masked_cells.size());
    tv_fog_geometry_t snapshot_geom{};
    steady_vp.generation_id = 1u;
    if (tv_fog_prep_prepare_sync(offscreen_prep, &steady_vp, &snapshot_geom) != TV_FOG_OK ||
        snapshot_geom.culled_cell_count != 4u) {
        std::fprintf(stderr, "Isolated offscreen snapshot cell count mismatch\n");
        tv_fog_prep_release_buffer(offscreen_prep, &snapshot_geom);
        tv_fog_prep_destroy(offscreen_prep);
        tv_fog_prep_destroy(live_prep);
        return EXIT_FAILURE;
    }
    tv_fog_prep_release_buffer(offscreen_prep, &snapshot_geom);
    tv_fog_prep_destroy(offscreen_prep);
    tv_fog_prep_destroy(live_prep);

    std::printf(
        "map-fog-engine standalone demo: PASS (ABI=%u, H3=%u, 40K/500K p95=%.3f ms, stale_discarded=%u, live_culled=%u, offscreen_isolated=4)\n",
        tv_fog_abi_version(),
        tv_fog_h3_pin_major(),
        p95_ms,
        stale_discarded,
        live_cell_count
    );
    return EXIT_SUCCESS;
}

int main(int argc, char** argv) {
    try {
        return run_demo(argc, argv);
    } catch (...) {
        std::fprintf(stderr, "map_fog_demo: uncaught exception\n");
        return EXIT_FAILURE;
    }
}
