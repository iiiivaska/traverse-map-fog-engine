#include "tv_fog_core.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

static_assert(sizeof(tv_fog_log_kv_t) == 16u, "tv_fog_log_kv_t must be 16 B");
static_assert(sizeof(tv_fog_log_record_t) == 128u, "tv_fog_log_record_t must be 128 B");
static_assert(TV_FOG_LOG_MAX_KV == 6u, "TV_FOG_LOG_MAX_KV must be 6");

namespace {

struct Capture {
    std::mutex mu;
    std::vector<tv_fog_log_record_t> records;
};

void capture_sink(const tv_fog_log_record_t* record, void* ctx) {
    if (record == nullptr || ctx == nullptr) {
        return;
    }
    auto* cap = static_cast<Capture*>(ctx);
    std::lock_guard<std::mutex> lock(cap->mu);
    cap->records.push_back(*record);
}

void dummy_sink(const tv_fog_log_record_t*, void*) {}

#define REQUIRE(cond, msg)                                                                  \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));          \
            return EXIT_FAILURE;                                                            \
        }                                                                                   \
    } while (0)

} // namespace

int main() {
    REQUIRE(tv_fog_log_dict_version() == TV_FOG_LOG_DICT_VERSION, "dict version");
    REQUIRE(tv_fog_log_register_sink(nullptr, nullptr) == TV_FOG_ERR_INVALID_ARG,
            "null sink must fail");

    Capture cap;
    REQUIRE(tv_fog_log_register_sink(&capture_sink, &cap) == TV_FOG_OK, "first register succeeds");
    REQUIRE(tv_fog_log_register_sink(&dummy_sink, nullptr) == TV_FOG_ERR_INVALID_ARG,
            "second register must fail without mutating sink");

    for (uint16_t ch = 0u; ch < static_cast<uint16_t>(TV_FOG_LOG_CH_COUNT); ++ch) {
        const char* cname = tv_fog_log_channel_name(ch);
        REQUIRE(cname != nullptr && std::strncmp(cname, "sdk.fog.", 8u) == 0, "channel prefix");
    }
    REQUIRE(tv_fog_log_channel_name(9999u) != nullptr, "unknown channel non-null");
    REQUIRE(tv_fog_log_event_name(9999u) != nullptr, "unknown event non-null");
    REQUIRE(tv_fog_log_key_name(9999u) != nullptr, "unknown key non-null");

    // 1. Release profile hard-clamps sdk.fog.maplibre to ERROR.
    tv_fog_log_set_runtime_profile(TV_FOG_PROFILE_RELEASE);
    tv_fog_log_set_channel_level(TV_FOG_LOG_CH_MAPLIBRE, TV_FOG_LOG_DEBUG);
    REQUIRE(tv_fog_log_get_channel_level(TV_FOG_LOG_CH_MAPLIBRE) == TV_FOG_LOG_ERROR,
            "Release profile must hard-clamp maplibre to ERROR");

    tv_fog_maplibre_ingest_event(TV_FOG_LOG_INFO, 1u, 0);
    tv_fog_maplibre_ingest_event(TV_FOG_LOG_WARN, 1u, 404);
    {
        std::lock_guard<std::mutex> lock(cap.mu);
        REQUIRE(cap.records.empty(), "Release clamp must suppress maplibre INFO/WARN");
    }

    tv_fog_maplibre_ingest_event(TV_FOG_LOG_ERROR, 1u, 404);
    {
        std::lock_guard<std::mutex> lock(cap.mu);
        REQUIRE(cap.records.size() == 1u, "Release maplibre ERROR must emit");
        REQUIRE(cap.records.back().event_id == TV_FOG_EV_MAPLIBRE_TILE_ERR, "tile error event");
        REQUIRE(cap.records.back().status_code == 404, "status code");
    }

    // 2. Real fog-prep emissions (PREP_CREATE, DATASET_CELLS, PREP_FRAME with GEO KVs, PREP_DESTROY).
    tv_fog_log_set_channel_level(TV_FOG_LOG_CH_PREP, TV_FOG_LOG_DEBUG);
    tv_fog_prep_t* prep = nullptr;
    REQUIRE(tv_fog_prep_create(&prep) == TV_FOG_OK, "prep create");
    const tv_fog_cell_input_t cell{0x8a1f1d48a25ffffull, 0x871f1d48affffffull, 52.515, 13.360, 76.0f, 0u};
    REQUIRE(tv_fog_prep_set_explored_cells(prep, &cell, 1u) == TV_FOG_OK, "set cells");
    const tv_fog_viewport_t vp{52.500, 52.530, 13.330, 13.390, 14.0, 0.0f, 0.15f, 1u};
    tv_fog_geometry_t geom{};
    REQUIRE(tv_fog_prep_prepare_sync(prep, &vp, &geom) == TV_FOG_OK, "prepare sync");
    tv_fog_prep_release_buffer(prep, &geom);
    tv_fog_prep_destroy(prep);

    bool saw_create = false;
    bool saw_frame = false;
    bool saw_geo = false;
    bool saw_destroy = false;
    {
        std::lock_guard<std::mutex> lock(cap.mu);
        for (const auto& r : cap.records) {
            REQUIRE(r.struct_size == 128u, "struct_size == 128");
            REQUIRE(r.mono_ns > 0ull, "mono_ns > 0");
            if (r.event_id == TV_FOG_EV_PREP_CREATE) saw_create = true;
            if (r.event_id == TV_FOG_EV_PREP_FRAME) saw_frame = true;
            if (r.event_id == TV_FOG_EV_PREP_DESTROY) saw_destroy = true;
            for (uint8_t i = 0u; i < r.kv_count; ++i) {
                if (r.kvs[i].sensitivity == TV_FOG_SENS_GEO) saw_geo = true;
            }
        }
    }
    REQUIRE(saw_create && saw_frame && saw_geo && saw_destroy, "expected fog-prep lifecycle + GEO KVs");

    std::printf("test_fog_log: PASS (maplibre Release clamp + fog-prep emissions verified)\n");
    return EXIT_SUCCESS;
}
