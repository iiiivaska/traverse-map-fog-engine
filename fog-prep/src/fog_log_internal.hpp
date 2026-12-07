#ifndef TV_FOG_LOG_INTERNAL_HPP
#define TV_FOG_LOG_INTERNAL_HPP

#include "tv_fog_core.h"

#include <atomic>
#include <cstdint>
#include <initializer_list>

namespace traverse::fog::detail {

extern std::atomic<uint8_t> g_channel_levels[TV_FOG_LOG_CH_COUNT];
extern std::atomic<uint8_t> g_sink_state;

inline bool log_level_enabled(uint16_t channel_id, tv_fog_log_level_t level) noexcept {
    if (channel_id >= static_cast<uint16_t>(TV_FOG_LOG_CH_COUNT)) {
        return false;
    }
    if (g_sink_state.load(std::memory_order_relaxed) != 2u) {
        return false;
    }
    return g_channel_levels[channel_id].load(std::memory_order_relaxed) <= static_cast<uint8_t>(level);
}

void log_mark_handle_created() noexcept;
uint64_t log_monotonic_boot_ns() noexcept;
void log_emit_impl(
    uint16_t channel_id,
    tv_fog_log_level_t level,
    uint16_t event_id,
    int32_t status_code,
    std::initializer_list<tv_fog_log_kv_t> kvs
) noexcept;

inline tv_fog_log_kv_t kv_u64(
    uint16_t key_id,
    uint64_t v,
    tv_fog_log_sensitivity_t sens = TV_FOG_SENS_NONE
) noexcept {
    tv_fog_log_kv_t kv{};
    kv.key_id = key_id;
    kv.type = static_cast<uint8_t>(TV_FOG_KV_U64);
    kv.sensitivity = static_cast<uint8_t>(sens);
    kv.value.u64 = v;
    return kv;
}

inline tv_fog_log_kv_t kv_f64(
    uint16_t key_id,
    double v,
    tv_fog_log_sensitivity_t sens = TV_FOG_SENS_NONE
) noexcept {
    tv_fog_log_kv_t kv{};
    kv.key_id = key_id;
    kv.type = static_cast<uint8_t>(TV_FOG_KV_F64);
    kv.sensitivity = static_cast<uint8_t>(sens);
    kv.value.f64 = v;
    return kv;
}

inline tv_fog_log_kv_t kv_enum(
    uint16_t key_id,
    uint32_t v,
    tv_fog_log_sensitivity_t sens = TV_FOG_SENS_NONE
) noexcept {
    tv_fog_log_kv_t kv{};
    kv.key_id = key_id;
    kv.type = static_cast<uint8_t>(TV_FOG_KV_ENUM_U32);
    kv.sensitivity = static_cast<uint8_t>(sens);
    kv.value.u64 = static_cast<uint64_t>(v);
    return kv;
}

} // namespace traverse::fog::detail

// INVARIANT (ADR-006 §3.1): checks relaxed atomic level before evaluating arguments or sampling clock.
#define TV_FOG_LOG_EMIT(ch, lvl, ev, status, ...)                                               \
    do {                                                                                        \
        if (::traverse::fog::detail::log_level_enabled((ch), (lvl))) [[unlikely]] {             \
            ::traverse::fog::detail::log_emit_impl((ch), (lvl), (ev), (status), {__VA_ARGS__}); \
        }                                                                                       \
    } while (0)

#endif /* TV_FOG_LOG_INTERNAL_HPP */
