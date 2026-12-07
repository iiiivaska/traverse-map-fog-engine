#include "fog_log_internal.hpp"
#include "tv_fog_core.h"

#include <atomic>
#include <cstdint>
#include <pthread.h>
#include <type_traits>

#if defined(__APPLE__)
#include <mach/mach_time.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#else
#include <chrono>
#endif

static_assert(sizeof(tv_fog_log_kv_t) == 16u, "tv_fog_log_kv_t must be 16 bytes");
static_assert(sizeof(tv_fog_log_record_t) == 128u, "tv_fog_log_record_t must be 128 bytes");
static_assert(std::is_standard_layout_v<tv_fog_log_record_t>, "tv_fog_log_record_t must be standard layout");
static_assert(std::is_trivially_copyable_v<tv_fog_log_record_t>, "tv_fog_log_record_t must be trivially copyable");

namespace traverse::fog::detail {

namespace {

#if defined(NDEBUG)
constexpr uint8_t kDefaultFogLogLevel = static_cast<uint8_t>(TV_FOG_LOG_WARN);
constexpr uint8_t kDefaultMapLibreLogLevel = static_cast<uint8_t>(TV_FOG_LOG_ERROR);
constexpr uint8_t kDefaultProfile = static_cast<uint8_t>(TV_FOG_PROFILE_RELEASE);
#else
constexpr uint8_t kDefaultFogLogLevel = static_cast<uint8_t>(TV_FOG_LOG_INFO);
constexpr uint8_t kDefaultMapLibreLogLevel = static_cast<uint8_t>(TV_FOG_LOG_INFO);
constexpr uint8_t kDefaultProfile = static_cast<uint8_t>(TV_FOG_PROFILE_DEBUG);
#endif

std::atomic<bool> g_handle_created{false};
std::atomic<uint8_t> g_runtime_profile{kDefaultProfile};
tv_fog_log_sink_fn g_sink_fn = nullptr;
void* g_sink_ctx = nullptr;

uint8_t maplibre_min_floor_for_profile(uint8_t profile) noexcept {
    switch (profile) {
        case static_cast<uint8_t>(TV_FOG_PROFILE_RELEASE):
            return static_cast<uint8_t>(TV_FOG_LOG_ERROR);
        case static_cast<uint8_t>(TV_FOG_PROFILE_BETA_DIAGNOSTIC):
            return static_cast<uint8_t>(TV_FOG_LOG_WARN);
        default:
            return static_cast<uint8_t>(TV_FOG_LOG_DEBUG);
    }
}

uint32_t current_tid_hash() noexcept {
    uint64_t raw_tid = 0u;
#if defined(__APPLE__)
    (void)::pthread_threadid_np(nullptr, &raw_tid);
#elif defined(__linux__)
    raw_tid = static_cast<uint64_t>(::syscall(SYS_gettid));
#else
    raw_tid = reinterpret_cast<uintptr_t>(::pthread_self());
#endif
    uint64_t x = raw_tid ^ 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30u)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27u)) * 0x94d049bb133111ebull;
    return static_cast<uint32_t>(x ^ (x >> 31u));
}

} // namespace

std::atomic<uint8_t> g_channel_levels[TV_FOG_LOG_CH_COUNT] = {
    {kDefaultFogLogLevel},
    {kDefaultFogLogLevel},
    {kDefaultFogLogLevel},
    {kDefaultMapLibreLogLevel},
};

std::atomic<uint8_t> g_sink_state{0u};

void log_mark_handle_created() noexcept {
    g_handle_created.store(true, std::memory_order_release);
}

uint64_t log_monotonic_boot_ns() noexcept {
#if defined(__APPLE__)
    static mach_timebase_info_data_t tb = []() noexcept {
        mach_timebase_info_data_t info{1u, 1u};
        (void)::mach_timebase_info(&info);
        if (info.denom == 0u) {
            info.numer = 1u;
            info.denom = 1u;
        }
        return info;
    }();
    const uint64_t ticks = ::mach_continuous_time();
    return static_cast<uint64_t>((static_cast<unsigned __int128>(ticks) * tb.numer) / tb.denom);
#elif defined(__linux__)
    struct timespec ts{};
    if (::clock_gettime(CLOCK_BOOTTIME, &ts) != 0) {
        (void)::clock_gettime(CLOCK_MONOTONIC, &ts);
    }
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
#else
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
#endif
}

void log_emit_impl(
    uint16_t channel_id,
    tv_fog_log_level_t level,
    uint16_t event_id,
    int32_t status_code,
    std::initializer_list<tv_fog_log_kv_t> kvs
) noexcept {
    if (g_sink_state.load(std::memory_order_acquire) != 2u) {
        return;
    }
    const tv_fog_log_sink_fn sink = g_sink_fn;
    void* const ctx = g_sink_ctx;
    if (sink == nullptr) {
        return;
    }

    tv_fog_log_record_t rec{};
    rec.struct_size = static_cast<uint32_t>(sizeof(tv_fog_log_record_t));
    rec.abi_version = static_cast<uint16_t>(TV_FOG_LOG_ABI_VERSION);
    rec.dict_version = static_cast<uint16_t>(TV_FOG_LOG_DICT_VERSION);
    rec.channel_id = channel_id;
    rec.event_id = event_id;
    rec.level = static_cast<uint8_t>(level);
    rec.status_code = status_code;
    rec.tid_hash = current_tid_hash();
    rec.mono_ns = log_monotonic_boot_ns();

    uint8_t n = 0u;
    for (const tv_fog_log_kv_t& kv : kvs) {
        if (n >= TV_FOG_LOG_MAX_KV) {
            break;
        }
        if (kv.type == static_cast<uint8_t>(TV_FOG_KV_NONE)) {
            continue;
        }
        rec.kvs[n] = kv;
        rec.kvs[n].reserved = 0u;
        ++n;
    }
    rec.kv_count = n;
    sink(&rec, ctx);
}

} // namespace traverse::fog::detail

extern "C" {

TV_FOG_API tv_fog_status_t tv_fog_log_register_sink(tv_fog_log_sink_fn fn, void* ctx) {
    if (fn == nullptr || traverse::fog::detail::g_handle_created.load(std::memory_order_acquire)) {
        return TV_FOG_ERR_INVALID_ARG;
    }
    uint8_t expected = 0u;
    if (!traverse::fog::detail::g_sink_state.compare_exchange_strong(
            expected, 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
        return TV_FOG_ERR_INVALID_ARG;
    }
    traverse::fog::detail::g_sink_fn = fn;
    traverse::fog::detail::g_sink_ctx = ctx;
    traverse::fog::detail::g_sink_state.store(2u, std::memory_order_release);
    return TV_FOG_OK;
}

TV_FOG_API void tv_fog_log_set_channel_level(uint16_t channel_id, tv_fog_log_level_t min_level) {
    if (channel_id >= static_cast<uint16_t>(TV_FOG_LOG_CH_COUNT)) {
        return;
    }
    uint8_t clamped =
        (static_cast<uint8_t>(min_level) > static_cast<uint8_t>(TV_FOG_LOG_OFF))
            ? static_cast<uint8_t>(TV_FOG_LOG_OFF)
            : static_cast<uint8_t>(min_level);
    if (channel_id == static_cast<uint16_t>(TV_FOG_LOG_CH_MAPLIBRE)) {
        const uint8_t floor_lvl = traverse::fog::detail::maplibre_min_floor_for_profile(
            traverse::fog::detail::g_runtime_profile.load(std::memory_order_relaxed));
        if (clamped < floor_lvl) {
            clamped = floor_lvl;
        }
    }
    traverse::fog::detail::g_channel_levels[channel_id].store(clamped, std::memory_order_relaxed);
}

TV_FOG_API tv_fog_log_level_t tv_fog_log_get_channel_level(uint16_t channel_id) {
    if (channel_id >= static_cast<uint16_t>(TV_FOG_LOG_CH_COUNT)) {
        return TV_FOG_LOG_OFF;
    }
    return static_cast<tv_fog_log_level_t>(
        traverse::fog::detail::g_channel_levels[channel_id].load(std::memory_order_relaxed));
}

TV_FOG_API void tv_fog_log_set_runtime_profile(tv_fog_log_profile_t profile) {
    const uint8_t p = (profile == TV_FOG_PROFILE_DEBUG || profile == TV_FOG_PROFILE_BETA_DIAGNOSTIC)
        ? static_cast<uint8_t>(profile)
        : static_cast<uint8_t>(TV_FOG_PROFILE_RELEASE);
    traverse::fog::detail::g_runtime_profile.store(p, std::memory_order_relaxed);
    const uint8_t floor_lvl = traverse::fog::detail::maplibre_min_floor_for_profile(p);
    auto& ml_lvl = traverse::fog::detail::g_channel_levels[TV_FOG_LOG_CH_MAPLIBRE];
    if (ml_lvl.load(std::memory_order_relaxed) < floor_lvl) {
        ml_lvl.store(floor_lvl, std::memory_order_relaxed);
    }
}

TV_FOG_API void tv_fog_maplibre_ingest_event(
    tv_fog_log_level_t severity,
    uint32_t category_code,
    int32_t status_code
) {
    const uint8_t floor_lvl = traverse::fog::detail::maplibre_min_floor_for_profile(
        traverse::fog::detail::g_runtime_profile.load(std::memory_order_relaxed));
    if (static_cast<uint8_t>(severity) < floor_lvl) {
        return;
    }
    if (!traverse::fog::detail::log_level_enabled(TV_FOG_LOG_CH_MAPLIBRE, severity)) {
        return;
    }
    uint16_t ev = static_cast<uint16_t>(TV_FOG_EV_MAPLIBRE_LOG);
    if (category_code == 1u) {
        ev = static_cast<uint16_t>(TV_FOG_EV_MAPLIBRE_TILE_ERR);
    } else if (category_code == 2u) {
        ev = static_cast<uint16_t>(TV_FOG_EV_MAPLIBRE_STYLE_ERR);
    } else if (category_code == 3u) {
        ev = static_cast<uint16_t>(TV_FOG_EV_MAPLIBRE_GL_ERR);
    }
    traverse::fog::detail::log_emit_impl(
        TV_FOG_LOG_CH_MAPLIBRE,
        severity,
        ev,
        status_code,
        {traverse::fog::detail::kv_enum(TV_FOG_KEY_MAPLIBRE_CAT, category_code)});
}

TV_FOG_API const char* tv_fog_log_event_name(uint16_t event_id) {
    switch (event_id) {
        case TV_FOG_EV_PREP_CREATE: return "PREP_CREATE";
        case TV_FOG_EV_PREP_DESTROY: return "PREP_DESTROY";
        case TV_FOG_EV_DATASET_CELLS: return "DATASET_CELLS";
        case TV_FOG_EV_DATASET_CORRIDORS: return "DATASET_CORRIDORS";
        case TV_FOG_EV_PREP_FRAME: return "PREP_FRAME";
        case TV_FOG_EV_PREP_STALE_DROP: return "PREP_STALE_DROP";
        case TV_FOG_EV_METAL_FRAME: return "METAL_FRAME";
        case TV_FOG_EV_METAL_ERR: return "METAL_ERR";
        case TV_FOG_EV_GLES_FRAME: return "GLES_FRAME";
        case TV_FOG_EV_GLES_ERR: return "GLES_ERR";
        case TV_FOG_EV_GLES_CONTEXT_LOST: return "GLES_CONTEXT_LOST";
        case TV_FOG_EV_GLES_STYLE_RELOAD: return "GLES_STYLE_RELOAD";
        case TV_FOG_EV_MAPLIBRE_LOG: return "MAPLIBRE_LOG";
        case TV_FOG_EV_MAPLIBRE_TILE_ERR: return "MAPLIBRE_TILE_ERR";
        case TV_FOG_EV_MAPLIBRE_STYLE_ERR: return "MAPLIBRE_STYLE_ERR";
        case TV_FOG_EV_MAPLIBRE_GL_ERR: return "MAPLIBRE_GL_ERR";
        default: return "UNKNOWN_EVENT";
    }
}

TV_FOG_API const char* tv_fog_log_channel_name(uint16_t channel_id) {
    switch (channel_id) {
        case TV_FOG_LOG_CH_PREP: return "sdk.fog.prep";
        case TV_FOG_LOG_CH_METAL: return "sdk.fog.metal";
        case TV_FOG_LOG_CH_GLES: return "sdk.fog.gles";
        case TV_FOG_LOG_CH_MAPLIBRE: return "sdk.fog.maplibre";
        default: return "sdk.fog.unknown";
    }
}

TV_FOG_API const char* tv_fog_log_key_name(uint16_t key_id) {
    switch (key_id) {
        case TV_FOG_KEY_NONE: return "none";
        case TV_FOG_KEY_CELL_COUNT: return "cell_count";
        case TV_FOG_KEY_BUCKET_COUNT: return "bucket_count";
        case TV_FOG_KEY_CAPSULE_COUNT: return "capsule_count";
        case TV_FOG_KEY_PREP_US: return "prep_us";
        case TV_FOG_KEY_LOD_MODE: return "lod_mode";
        case TV_FOG_KEY_SLOT_INDEX: return "slot_index";
        case TV_FOG_KEY_STALE_DROPS: return "stale_drops";
        case TV_FOG_KEY_GL_ERROR: return "gl_error";
        case TV_FOG_KEY_FRAME_US: return "frame_us";
        case TV_FOG_KEY_MAPLIBRE_CAT: return "maplibre_cat";
        case TV_FOG_KEY_ZOOM: return "zoom";
        case TV_FOG_KEY_ANCHOR_X: return "anchor_x";
        default: return "unknown_key";
    }
}

TV_FOG_API uint16_t tv_fog_log_dict_version(void) {
    return static_cast<uint16_t>(TV_FOG_LOG_DICT_VERSION);
}

} // extern "C"
