#include "fog_log_internal.hpp"
#include "tv_fog_core.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>

namespace {

std::atomic<int> g_sink_calls{0};
std::atomic<int> g_arg_evals{0};

void counting_sink(const tv_fog_log_record_t* record, void*) {
    if (record != nullptr) {
        g_sink_calls.fetch_add(1, std::memory_order_relaxed);
    }
}

uint64_t side_effect_arg() noexcept {
    g_arg_evals.fetch_add(1, std::memory_order_relaxed);
    return 42ull;
}

#define REQUIRE(cond, msg)                                                                  \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));          \
            return EXIT_FAILURE;                                                            \
        }                                                                                   \
    } while (0)

} // namespace

int main() {
    REQUIRE(tv_fog_log_register_sink(&counting_sink, nullptr) == TV_FOG_OK, "register sink");
    tv_fog_log_set_channel_level(TV_FOG_LOG_CH_PREP, TV_FOG_LOG_WARN);

    TV_FOG_LOG_EMIT(
        TV_FOG_LOG_CH_PREP,
        TV_FOG_LOG_DEBUG,
        TV_FOG_EV_PREP_FRAME,
        static_cast<int32_t>(TV_FOG_OK),
        traverse::fog::detail::kv_u64(TV_FOG_KEY_CELL_COUNT, side_effect_arg()));
    REQUIRE(g_arg_evals.load() == 0, "arguments must not evaluate when level < min_level");
    REQUIRE(g_sink_calls.load() == 0, "sink must not be invoked when level < min_level");

    TV_FOG_LOG_EMIT(
        TV_FOG_LOG_CH_PREP,
        TV_FOG_LOG_WARN,
        TV_FOG_EV_PREP_STALE_DROP,
        static_cast<int32_t>(TV_FOG_ERR_STALE_GENERATION),
        traverse::fog::detail::kv_u64(TV_FOG_KEY_STALE_DROPS, side_effect_arg()));
    REQUIRE(g_arg_evals.load() == 1, "argument must evaluate once when enabled");
    REQUIRE(g_sink_calls.load() == 1, "sink must be invoked once");

    traverse::fog::detail::log_mark_handle_created();
    REQUIRE(tv_fog_log_register_sink(&counting_sink, nullptr) == TV_FOG_ERR_INVALID_ARG,
            "register after handle creation must fail");

    std::printf("test_fog_log_macro: PASS\n");
    return EXIT_SUCCESS;
}
