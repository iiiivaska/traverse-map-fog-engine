#include "fog_log_internal.hpp"
#include "tv_fog_core.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <type_traits>
#include <vector>

static_assert(std::is_standard_layout_v<tv_fog_cell_input_t>,
              "tv_fog_cell_input_t must stay flat C11 standard-layout POD");
static_assert(std::is_trivially_copyable_v<tv_fog_cell_input_t>,
              "tv_fog_cell_input_t must stay trivially copyable");
static_assert(std::is_standard_layout_v<tv_fog_corridor_point_t>,
              "tv_fog_corridor_point_t must stay flat C11 standard-layout POD");
static_assert(std::is_trivially_copyable_v<tv_fog_corridor_point_t>,
              "tv_fog_corridor_point_t must stay trivially copyable");
static_assert(std::is_standard_layout_v<tv_fog_viewport_t>,
              "tv_fog_viewport_t must stay flat C11 standard-layout POD");
static_assert(std::is_trivially_copyable_v<tv_fog_viewport_t>,
              "tv_fog_viewport_t must stay trivially copyable");
static_assert(std::is_standard_layout_v<tv_fog_geometry_t>,
              "tv_fog_geometry_t must stay flat C11 standard-layout POD");
static_assert(std::is_trivially_copyable_v<tv_fog_geometry_t>,
              "tv_fog_geometry_t must stay trivially copyable across .so boundaries");

namespace traverse::fog::detail {

constexpr double kPi = 3.14159265358979323846;
constexpr double kEarthCircumferenceMeters = 40075016.68557849;
constexpr double kMaxMercatorLat = 85.05112878;
constexpr double kDetailZoomThreshold = 10.0;
constexpr double kViewportEpsilon = 1e-9;
constexpr uint32_t kSpatialGridDim = 32768u; // ~1.22 km at equator (Res 7 scale)

constexpr uint32_t kAsyncSlotCount = 4u;
constexpr uint32_t kSyncSlotCount = 2u;
constexpr uint32_t kTotalSlotCount = kAsyncSlotCount + kSyncSlotCount;
constexpr uint32_t kInvalidSlot = UINT32_MAX;

// Deliberately non-static internal C++ symbol used to verify symbol hygiene:
// MUST stay hidden from exported dynamic symbol tables.
uint32_t internal_double_buffer_slots() noexcept {
    return kAsyncSlotCount;
}

bool validate_fog_buffer_len(size_t len) noexcept {
    constexpr size_t kMaxFogBufferBytes = static_cast<size_t>(32u) * 1024u * 1024u;
    return len > 0u && len <= kMaxFogBufferBytes && internal_double_buffer_slots() >= 2u;
}

inline double lat_to_mercator_y(double lat_deg) noexcept {
    const double clamped = std::clamp(lat_deg, -kMaxMercatorLat, kMaxMercatorLat);
    const double rad = clamped * (kPi / 180.0);
    const double sin_lat = std::sin(rad);
    return 0.5 - std::log((1.0 + sin_lat) / (1.0 - sin_lat)) / (4.0 * kPi);
}

inline double lon_to_mercator_x(double lon_deg) noexcept {
    const double clamped = std::clamp(lon_deg, -180.0, 180.0);
    return (clamped + 180.0) / 360.0;
}

inline float meters_to_mercator(double meters, double lat_deg) noexcept {
    const double clamped = std::clamp(lat_deg, -kMaxMercatorLat, kMaxMercatorLat);
    const double cos_lat = std::max(0.01, std::cos(clamped * (kPi / 180.0)));
    return static_cast<float>(meters / (kEarthCircumferenceMeters * cos_lat));
}

inline uint64_t spatial_grid_key(double mx, double my) noexcept {
    const double cx = std::clamp(mx, 0.0, 0.999999999);
    const double cy = std::clamp(my, 0.0, 0.999999999);
    const auto gx = static_cast<uint64_t>(cx * static_cast<double>(kSpatialGridDim));
    const auto gy = static_cast<uint64_t>(cy * static_cast<double>(kSpatialGridDim));
    return (gx << 32u) | gy;
}

inline bool is_valid_lat_lon(double lat, double lon) noexcept {
    return std::isfinite(lat) && std::isfinite(lon) &&
           lat >= -90.0 && lat <= 90.0 &&
           lon >= -180.0 && lon <= 180.0;
}

inline bool is_valid_viewport(const tv_fog_viewport_t& vp) noexcept {
    if (!is_valid_lat_lon(vp.min_lat, vp.min_lon) ||
        !is_valid_lat_lon(vp.max_lat, vp.max_lon)) {
        return false;
    }
    if (vp.min_lat > vp.max_lat || vp.min_lon > vp.max_lon) {
        return false;
    }
    if (!std::isfinite(vp.zoom) || vp.zoom < 0.0 || vp.zoom > 24.0) {
        return false;
    }
    if (!std::isfinite(vp.pitch_deg) || !std::isfinite(vp.pad_ratio)) {
        return false;
    }
    return true;
}

inline bool viewports_equal(const tv_fog_viewport_t& a, const tv_fog_viewport_t& b) noexcept {
    return std::abs(a.min_lat - b.min_lat) <= kViewportEpsilon &&
           std::abs(a.max_lat - b.max_lat) <= kViewportEpsilon &&
           std::abs(a.min_lon - b.min_lon) <= kViewportEpsilon &&
           std::abs(a.max_lon - b.max_lon) <= kViewportEpsilon &&
           std::abs(a.zoom - b.zoom) <= kViewportEpsilon &&
           std::abs(static_cast<double>(a.pitch_deg) - static_cast<double>(b.pitch_deg)) <= 1e-5 &&
           std::abs(static_cast<double>(a.pad_ratio) - static_cast<double>(b.pad_ratio)) <= 1e-5;
}

struct PrecomputedCell {
    double mx{0.0};
    double my{0.0};
    float radius_merc{0.0f};
};

struct CellBucket {
    uint64_t bucket_id{0u};
    double min_mx{1.0};
    double max_mx{0.0};
    double min_my{1.0};
    double max_my{0.0};
    double centroid_mx{0.0};
    double centroid_my{0.0};
    float cluster_radius_merc{0.0f};
    uint32_t offset{0u};
    uint32_t count{0u};
};

struct PrecomputedCapsule {
    float rel_ax{0.0f};
    float rel_ay{0.0f};
    float rel_bx{0.0f};
    float rel_by{0.0f};
    float radius_merc{0.0f};
};

struct CapsuleBucket {
    uint64_t bucket_id{0u};
    double origin_mx{0.0};
    double origin_my{0.0};
    double min_mx{1.0};
    double max_mx{0.0};
    double min_my{1.0};
    double max_my{0.0};
    uint32_t offset{0u};
    uint32_t count{0u};
};

struct CellIndex {
    std::vector<PrecomputedCell> cells;
    std::vector<CellBucket> buckets;
};

struct CorridorIndex {
    std::vector<PrecomputedCapsule> capsules;
    std::vector<CapsuleBucket> buckets;
};

struct PreparedDataset {
    std::shared_ptr<const CellIndex> cell_index;
    std::shared_ptr<const CorridorIndex> corridor_index;
    uint64_t data_version{0u};
};

struct BufferSlot {
    std::vector<float> cell_xyr;
    std::vector<float> capsules;
    tv_fog_geometry_t meta{};
    uint32_t refcount{0u};
    bool in_use{false};
};

std::shared_ptr<const CellIndex> build_cell_index(
    const tv_fog_cell_input_t* cells,
    size_t count
) {
    auto index = std::make_shared<CellIndex>();
    if (cells == nullptr || count == 0u) {
        return index;
    }

    struct TaggedCell {
        uint64_t bucket_id;
        PrecomputedCell cell;
    };

    std::vector<TaggedCell> tagged;
    tagged.reserve(count);

    for (size_t i = 0; i < count; ++i) {
        const auto& c = cells[i];
        if (!is_valid_lat_lon(c.center_lat, c.center_lon)) {
            continue;
        }
        const double mx = lon_to_mercator_x(c.center_lon);
        const double my = lat_to_mercator_y(c.center_lat);
        const float raw_r = (std::isfinite(c.radius_m) && c.radius_m > 0.0f)
            ? std::clamp(c.radius_m, 10.0f, 5000.0f)
            : 76.0f; // H3 Res 10 default radius (~152 m diameter)
        const float r_merc = meters_to_mercator(static_cast<double>(raw_r), c.center_lat);
        const uint64_t bkey = (c.parent_bucket_id != 0u)
            ? c.parent_bucket_id
            : spatial_grid_key(mx, my);
        tagged.push_back(TaggedCell{bkey, PrecomputedCell{mx, my, r_merc}});
    }

    if (tagged.empty()) {
        return index;
    }

    std::sort(tagged.begin(), tagged.end(),
              [](const TaggedCell& a, const TaggedCell& b) {
                  return a.bucket_id < b.bucket_id;
              });

    index->cells.reserve(tagged.size());
    size_t i = 0;
    while (i < tagged.size()) {
        const uint64_t bid = tagged[i].bucket_id;
        const auto offset = static_cast<uint32_t>(index->cells.size());
        double min_x = 1.0;
        double max_x = 0.0;
        double min_y = 1.0;
        double max_y = 0.0;
        double sum_x = 0.0;
        double sum_y = 0.0;
        double sum_r = 0.0;
        uint32_t n = 0u;

        while (i < tagged.size() && tagged[i].bucket_id == bid) {
            const auto& cell = tagged[i].cell;
            const double r = static_cast<double>(cell.radius_merc);
            min_x = std::min(min_x, cell.mx - r);
            max_x = std::max(max_x, cell.mx + r);
            min_y = std::min(min_y, cell.my - r);
            max_y = std::max(max_y, cell.my + r);
            sum_x += cell.mx;
            sum_y += cell.my;
            sum_r += r;
            index->cells.push_back(cell);
            ++n;
            ++i;
        }

        const double cx = sum_x / static_cast<double>(n);
        const double cy = sum_y / static_cast<double>(n);
        const double half_dx = 0.5 * (max_x - min_x);
        const double half_dy = 0.5 * (max_y - min_y);
        const double mean_r = sum_r / static_cast<double>(n);
        const double cluster_r = std::max(mean_r * 2.0, std::hypot(half_dx, half_dy));

        CellBucket bucket{};
        bucket.bucket_id = bid;
        bucket.min_mx = min_x;
        bucket.max_mx = max_x;
        bucket.min_my = min_y;
        bucket.max_my = max_y;
        bucket.centroid_mx = cx;
        bucket.centroid_my = cy;
        bucket.cluster_radius_merc = static_cast<float>(cluster_r);
        bucket.offset = offset;
        bucket.count = n;
        index->buckets.push_back(bucket);
    }

    return index;
}

std::shared_ptr<const CorridorIndex> build_corridor_index(
    const tv_fog_corridor_point_t* points,
    size_t count
) {
    auto index = std::make_shared<CorridorIndex>();
    if (points == nullptr || count == 0u) {
        return index;
    }

    struct RawCapsule {
        uint64_t bucket_id;
        double ax;
        double ay;
        double bx;
        double by;
        float radius_merc;
    };

    std::vector<RawCapsule> raw_capsules;
    raw_capsules.reserve(std::min<size_t>(count, 131072u));

    bool has_anchor = false;
    double anchor_mx = 0.0;
    double anchor_my = 0.0;
    float anchor_r_merc = 0.0f;

    for (size_t i = 0; i < count; ++i) {
        const auto& pt = points[i];
        if (!is_valid_lat_lon(pt.lat, pt.lon)) {
            has_anchor = false;
            continue;
        }

        const double mx = lon_to_mercator_x(pt.lon);
        const double my = lat_to_mercator_y(pt.lat);
        // Canonical cycling corridor half-width is 40-60 m (ADR-002 §2.2).
        const float raw_r = (std::isfinite(pt.radius_m) && pt.radius_m > 0.0f)
            ? std::clamp(pt.radius_m, 15.0f, 150.0f)
            : 50.0f;
        const float r_merc = meters_to_mercator(static_cast<double>(raw_r), pt.lat);

        if (pt.segment_break != 0u || !has_anchor) {
            anchor_mx = mx;
            anchor_my = my;
            anchor_r_merc = r_merc;
            has_anchor = true;
            continue;
        }

        double dx = mx - anchor_mx;
        const double dy = my - anchor_my;
        const bool crosses_antimeridian = std::abs(dx) > 0.5;
        const double wrapped_dx = crosses_antimeridian ? (dx > 0.5 ? dx - 1.0 : dx + 1.0) : dx;
        const double dist_sq = wrapped_dx * wrapped_dx + dy * dy;
        const float cap_r = 0.5f * (anchor_r_merc + r_merc);
        // Merge micro-steps (< 0.28 * corridor_radius, i.e. ~14 m for 50 m corridor)
        // unless this is the end of the strip (next point breaks or ends) or crosses antimeridian.
        const bool is_strip_end = (i + 1u == count) || (points[i + 1u].segment_break != 0u);
        const double min_step = static_cast<double>(cap_r) * 0.28;

        if (!crosses_antimeridian && !is_strip_end && dist_sq < (min_step * min_step)) {
            continue;
        }

        auto emit_capsule = [&](double ax, double ay, double bx, double by) {
            const double mid_x = 0.5 * (ax + bx);
            const double mid_y = 0.5 * (ay + by);
            const uint64_t bkey = spatial_grid_key(mid_x, mid_y);
            raw_capsules.push_back(RawCapsule{bkey, ax, ay, bx, by, cap_r});
        };

        if (crosses_antimeridian && std::abs(wrapped_dx) > 1e-12) {
            // Split segment cleanly at +/-180 deg world boundary so capsules never span the globe.
            if (dx < -0.5) {
                // Moving eastward: +180 (x=1.0) -> -180 (x=0.0).
                const double t = std::clamp((1.0 - anchor_mx) / wrapped_dx, 0.0, 1.0);
                const double y_cross = anchor_my + t * dy;
                emit_capsule(anchor_mx, anchor_my, 1.0, y_cross);
                emit_capsule(0.0, y_cross, mx, my);
            } else {
                // Moving westward: -180 (x=0.0) -> +180 (x=1.0).
                const double t = std::clamp((0.0 - anchor_mx) / wrapped_dx, 0.0, 1.0);
                const double y_cross = anchor_my + t * dy;
                emit_capsule(anchor_mx, anchor_my, 0.0, y_cross);
                emit_capsule(1.0, y_cross, mx, my);
            }
        } else {
            emit_capsule(anchor_mx, anchor_my, mx, my);
        }

        anchor_mx = mx;
        anchor_my = my;
        anchor_r_merc = r_merc;
    }

    if (raw_capsules.empty()) {
        return index;
    }

    std::sort(raw_capsules.begin(), raw_capsules.end(),
              [](const RawCapsule& a, const RawCapsule& b) {
                  return a.bucket_id < b.bucket_id;
              });

    index->capsules.reserve(raw_capsules.size());
    size_t i = 0;
    while (i < raw_capsules.size()) {
        const uint64_t bid = raw_capsules[i].bucket_id;
        const auto offset = static_cast<uint32_t>(index->capsules.size());

        // First pass over bucket to compute exact AABB and bucket origin.
        size_t j = i;
        double min_x = 1.0;
        double max_x = 0.0;
        double min_y = 1.0;
        double max_y = 0.0;
        while (j < raw_capsules.size() && raw_capsules[j].bucket_id == bid) {
            const auto& c = raw_capsules[j];
            const double r = static_cast<double>(c.radius_merc);
            min_x = std::min(min_x, std::min(c.ax, c.bx) - r);
            max_x = std::max(max_x, std::max(c.ax, c.bx) + r);
            min_y = std::min(min_y, std::min(c.ay, c.by) - r);
            max_y = std::max(max_y, std::max(c.ay, c.by) + r);
            ++j;
        }

        const double origin_x = 0.5 * (min_x + max_x);
        const double origin_y = 0.5 * (min_y + max_y);

        for (size_t k = i; k < j; ++k) {
            const auto& c = raw_capsules[k];
            index->capsules.push_back(PrecomputedCapsule{
                static_cast<float>(c.ax - origin_x),
                static_cast<float>(c.ay - origin_y),
                static_cast<float>(c.bx - origin_x),
                static_cast<float>(c.by - origin_y),
                c.radius_merc
            });
        }

        CapsuleBucket bucket{};
        bucket.bucket_id = bid;
        bucket.origin_mx = origin_x;
        bucket.origin_my = origin_y;
        bucket.min_mx = min_x;
        bucket.max_mx = max_x;
        bucket.min_my = min_y;
        bucket.max_my = max_y;
        bucket.offset = offset;
        bucket.count = static_cast<uint32_t>(j - i);
        index->buckets.push_back(bucket);

        i = j;
    }

    return index;
}

template <typename AbortPred>
bool populate_slot_geometry(
    const PreparedDataset& dataset,
    const tv_fog_viewport_t& vp,
    bool is_dirty,
    uint32_t slot_index,
    uint32_t stale_discarded_count,
    BufferSlot& slot,
    AbortPred&& should_abort
) {
    const auto t0 = std::chrono::steady_clock::now();

    const double raw_min_mx = lon_to_mercator_x(vp.min_lon);
    const double raw_max_mx = lon_to_mercator_x(vp.max_lon);
    const double y_north = lat_to_mercator_y(vp.max_lat);
    const double y_south = lat_to_mercator_y(vp.min_lat);
    const double raw_min_my = std::min(y_north, y_south);
    const double raw_max_my = std::max(y_north, y_south);

    const double anchor_mx = 0.5 * (raw_min_mx + raw_max_mx);
    const double anchor_my = 0.5 * (raw_min_my + raw_max_my);

    const double pitch_clamped = std::clamp(static_cast<double>(vp.pitch_deg), 0.0, 60.0);
    const double base_pad = std::clamp(static_cast<double>(vp.pad_ratio), 0.0, 1.0);
    // Perspective tilt at pitch 60 deg extends horizon visibility: add up to +25% margin.
    const double eff_pad = base_pad + (pitch_clamped / 60.0) * 0.25;

    const double span_x = std::max(1e-9, raw_max_mx - raw_min_mx);
    const double span_y = std::max(1e-9, raw_max_my - raw_min_my);
    const double cull_min_mx = std::max(0.0, raw_min_mx - span_x * eff_pad);
    const double cull_max_mx = std::min(1.0, raw_max_mx + span_x * eff_pad);
    const double cull_min_my = std::max(0.0, raw_min_my - span_y * eff_pad);
    const double cull_max_my = std::min(1.0, raw_max_my + span_y * eff_pad);

    const tv_fog_lod_mode_t lod_mode =
        (vp.zoom < kDetailZoomThreshold) ? TV_FOG_LOD_CLUSTERS : TV_FOG_LOD_DETAIL;

    slot.cell_xyr.clear();
    slot.capsules.clear();

    uint32_t culled_cells = 0u;
    uint32_t culled_capsules = 0u;

    if (dataset.cell_index != nullptr) {
        const auto& cell_idx = *dataset.cell_index;
        if (lod_mode == TV_FOG_LOD_CLUSTERS) {
            slot.cell_xyr.resize(cell_idx.buckets.size() * TV_FOG_CELL_FLOAT_STRIDE);
            float* out = slot.cell_xyr.data();
            for (size_t b = 0; b < cell_idx.buckets.size(); ++b) {
                if ((b & 1023u) == 0u && should_abort()) {
                    return false;
                }
                const auto& bucket = cell_idx.buckets[b];
                if (bucket.max_mx < cull_min_mx || bucket.min_mx > cull_max_mx ||
                    bucket.max_my < cull_min_my || bucket.min_my > cull_max_my) {
                    continue;
                }
                *out++ = static_cast<float>(bucket.centroid_mx - anchor_mx);
                *out++ = static_cast<float>(bucket.centroid_my - anchor_my);
                *out++ = bucket.cluster_radius_merc;
                ++culled_cells;
            }
            slot.cell_xyr.resize(static_cast<size_t>(culled_cells) * TV_FOG_CELL_FLOAT_STRIDE);
        } else {
            size_t upper_cells = 0u;
            for (const auto& bucket : cell_idx.buckets) {
                if (!(bucket.max_mx < cull_min_mx || bucket.min_mx > cull_max_mx ||
                      bucket.max_my < cull_min_my || bucket.min_my > cull_max_my)) {
                    upper_cells += bucket.count;
                }
            }
            slot.cell_xyr.resize(upper_cells * TV_FOG_CELL_FLOAT_STRIDE);
            float* out = slot.cell_xyr.data();
            size_t processed = 0u;
            for (const auto& bucket : cell_idx.buckets) {
                if (bucket.max_mx < cull_min_mx || bucket.min_mx > cull_max_mx ||
                    bucket.max_my < cull_min_my || bucket.min_my > cull_max_my) {
                    continue;
                }
                const bool fully_inside =
                    bucket.min_mx >= cull_min_mx && bucket.max_mx <= cull_max_mx &&
                    bucket.min_my >= cull_min_my && bucket.max_my <= cull_max_my;

                const auto* base = cell_idx.cells.data() + bucket.offset;
                const uint32_t count = bucket.count;
                if (fully_inside) {
                    for (uint32_t k = 0; k < count; ++k) {
                        if ((++processed & 4095u) == 0u && should_abort()) {
                            return false;
                        }
                        const auto& c = base[k];
                        *out++ = static_cast<float>(c.mx - anchor_mx);
                        *out++ = static_cast<float>(c.my - anchor_my);
                        *out++ = c.radius_merc;
                    }
                    culled_cells += count;
                } else {
                    for (uint32_t k = 0; k < count; ++k) {
                        if ((++processed & 4095u) == 0u && should_abort()) {
                            return false;
                        }
                        const auto& c = base[k];
                        const double r = static_cast<double>(c.radius_merc);
                        if (c.mx + r < cull_min_mx || c.mx - r > cull_max_mx ||
                            c.my + r < cull_min_my || c.my - r > cull_max_my) {
                            continue;
                        }
                        *out++ = static_cast<float>(c.mx - anchor_mx);
                        *out++ = static_cast<float>(c.my - anchor_my);
                        *out++ = c.radius_merc;
                        ++culled_cells;
                    }
                }
            }
            slot.cell_xyr.resize(static_cast<size_t>(culled_cells) * TV_FOG_CELL_FLOAT_STRIDE);
        }
    }

    if (lod_mode == TV_FOG_LOD_DETAIL && dataset.corridor_index != nullptr) {
        const auto& cor_idx = *dataset.corridor_index;
        size_t upper_caps = 0u;
        for (const auto& bucket : cor_idx.buckets) {
            if (!(bucket.max_mx < cull_min_mx || bucket.min_mx > cull_max_mx ||
                  bucket.max_my < cull_min_my || bucket.min_my > cull_max_my)) {
                upper_caps += bucket.count;
            }
        }
        slot.capsules.resize(upper_caps * TV_FOG_CAPSULE_FLOAT_STRIDE);
        float* out = slot.capsules.data();
        size_t processed = 0u;
        for (const auto& bucket : cor_idx.buckets) {
            if (bucket.max_mx < cull_min_mx || bucket.min_mx > cull_max_mx ||
                bucket.max_my < cull_min_my || bucket.min_my > cull_max_my) {
                continue;
            }

            const bool fully_inside =
                bucket.min_mx >= cull_min_mx && bucket.max_mx <= cull_max_mx &&
                bucket.min_my >= cull_min_my && bucket.max_my <= cull_max_my;

            const float dx = static_cast<float>(bucket.origin_mx - anchor_mx);
            const float dy = static_cast<float>(bucket.origin_my - anchor_my);
            const auto* base = cor_idx.capsules.data() + bucket.offset;
            const uint32_t count = bucket.count;

            if (fully_inside) {
                for (uint32_t k = 0; k < count; ++k) {
                    if ((++processed & 4095u) == 0u && should_abort()) {
                        return false;
                    }
                    const auto& cap = base[k];
                    *out++ = cap.rel_ax + dx;
                    *out++ = cap.rel_ay + dy;
                    *out++ = cap.rel_bx + dx;
                    *out++ = cap.rel_by + dy;
                    *out++ = cap.radius_merc;
                }
                culled_capsules += count;
            } else {
                const float rel_min_x = static_cast<float>(cull_min_mx - bucket.origin_mx);
                const float rel_max_x = static_cast<float>(cull_max_mx - bucket.origin_mx);
                const float rel_min_y = static_cast<float>(cull_min_my - bucket.origin_my);
                const float rel_max_y = static_cast<float>(cull_max_my - bucket.origin_my);
                for (uint32_t k = 0; k < count; ++k) {
                    if ((++processed & 4095u) == 0u && should_abort()) {
                        return false;
                    }
                    const auto& cap = base[k];
                    const float r = cap.radius_merc;
                    const float min_x = cap.rel_ax < cap.rel_bx ? cap.rel_ax : cap.rel_bx;
                    const float max_x = cap.rel_ax > cap.rel_bx ? cap.rel_ax : cap.rel_bx;
                    const float min_y = cap.rel_ay < cap.rel_by ? cap.rel_ay : cap.rel_by;
                    const float max_y = cap.rel_ay > cap.rel_by ? cap.rel_ay : cap.rel_by;
                    if (max_x + r < rel_min_x || min_x - r > rel_max_x ||
                        max_y + r < rel_min_y || min_y - r > rel_max_y) {
                        continue;
                    }
                    *out++ = cap.rel_ax + dx;
                    *out++ = cap.rel_ay + dy;
                    *out++ = cap.rel_bx + dx;
                    *out++ = cap.rel_by + dy;
                    *out++ = r;
                    ++culled_capsules;
                }
            }
        }
        slot.capsules.resize(static_cast<size_t>(culled_capsules) * TV_FOG_CAPSULE_FLOAT_STRIDE);
    }

    const auto t1 = std::chrono::steady_clock::now();
    const auto elapsed_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()
    );

    slot.meta.generation_id = vp.generation_id;
    slot.meta.anchor_mercator_x = anchor_mx;
    slot.meta.anchor_mercator_y = anchor_my;
    slot.meta.zoom = vp.zoom;
    slot.meta.cell_vertices_xyr = slot.cell_xyr.empty() ? nullptr : slot.cell_xyr.data();
    slot.meta.capsule_vertices = slot.capsules.empty() ? nullptr : slot.capsules.data();
    slot.meta.culled_cell_count = culled_cells;
    slot.meta.culled_capsule_count = culled_capsules;
    slot.meta.lod_mode = static_cast<uint32_t>(lod_mode);
    slot.meta.dirty = is_dirty ? 1u : 0u;
    slot.meta.slot_index = slot_index;
    slot.meta.stale_discarded_count = stale_discarded_count;
    slot.meta.data_version = dataset.data_version;
    slot.meta.prep_time_us = elapsed_us;
    return true;
}

} // namespace traverse::fog::detail

struct tv_fog_prep_t {
    std::mutex mutex;
    std::condition_variable job_cv;
    std::condition_variable ready_cv;

    std::shared_ptr<const traverse::fog::detail::PreparedDataset> dataset;
    std::array<traverse::fog::detail::BufferSlot, traverse::fog::detail::kTotalSlotCount> slots{};

    uint32_t latest_ready_slot{traverse::fog::detail::kInvalidSlot};

    tv_fog_viewport_t pending_viewport{};
    bool has_pending_job{false};
    bool has_last_async_vp{false};
    tv_fog_viewport_t last_async_vp{};
    uint64_t last_async_data_version{0u};

    bool has_last_sync_vp{false};
    tv_fog_viewport_t last_sync_vp{};
    uint64_t last_sync_data_version{0u};

    uint32_t stale_discarded_count{0u};
    bool shutdown{false};

    std::atomic<uint64_t> latest_submitted_generation{0u};
    std::atomic<bool> shutdown_flag{false};

    std::thread worker;

    tv_fog_prep_t() {
        auto empty_ds = std::make_shared<traverse::fog::detail::PreparedDataset>();
        empty_ds->cell_index = std::make_shared<traverse::fog::detail::CellIndex>();
        empty_ds->corridor_index = std::make_shared<traverse::fog::detail::CorridorIndex>();
        empty_ds->data_version = 0u;
        dataset = std::move(empty_ds);

        worker = std::thread([this]() { worker_loop(); });
    }

    ~tv_fog_prep_t() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            shutdown = true;
            shutdown_flag.store(true, std::memory_order_release);
        }
        job_cv.notify_all();
        ready_cv.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
    }

    uint32_t pick_free_async_slot_locked() const noexcept {
        for (uint32_t i = 0; i < traverse::fog::detail::kAsyncSlotCount; ++i) {
            if (!slots[i].in_use && slots[i].refcount == 0u && i != latest_ready_slot) {
                return i;
            }
        }
        return traverse::fog::detail::kInvalidSlot;
    }

    void worker_loop() {
        using namespace traverse::fog::detail;

        std::unique_lock<std::mutex> lock(mutex);
        while (!shutdown) {
            job_cv.wait(lock, [this]() {
                if (shutdown) {
                    return true;
                }
                return has_pending_job && pick_free_async_slot_locked() != kInvalidSlot;
            });

            if (shutdown) {
                break;
            }

            const uint32_t slot_idx = pick_free_async_slot_locked();
            if (slot_idx == kInvalidSlot || !has_pending_job) {
                continue;
            }

            const tv_fog_viewport_t vp = pending_viewport;
            has_pending_job = false;

            const auto ds = dataset;
            const bool is_dirty = !has_last_async_vp ||
                                  last_async_data_version != ds->data_version ||
                                  !viewports_equal(last_async_vp, vp);
            const uint32_t stale_snapshot = stale_discarded_count;

            slots[slot_idx].in_use = true;
            const uint64_t job_gen = vp.generation_id;

            // Fast path when viewport & dataset are unchanged and a ready buffer exists:
            // reuse already-culled vectors so Pass 1 sees dirty == 0 without re-culling.
            if (!is_dirty && latest_ready_slot != kInvalidSlot) {
                const uint32_t prev_slot = latest_ready_slot;
                // Increment refcount while copying outside the lock to prevent mutation.
                slots[prev_slot].refcount++;
                lock.unlock();

                BufferSlot& dst = slots[slot_idx];
                const BufferSlot& src = slots[prev_slot];
                dst.cell_xyr = src.cell_xyr;
                dst.capsules = src.capsules;
                dst.meta = src.meta;
                dst.meta.generation_id = job_gen;
                dst.meta.dirty = 0u;
                dst.meta.slot_index = slot_idx;
                dst.meta.stale_discarded_count = stale_snapshot;
                dst.meta.prep_time_us = 0u;
                dst.meta.cell_vertices_xyr = dst.cell_xyr.empty() ? nullptr : dst.cell_xyr.data();
                dst.meta.capsule_vertices = dst.capsules.empty() ? nullptr : dst.capsules.data();

                lock.lock();
                if (slots[prev_slot].refcount > 0u) {
                    slots[prev_slot].refcount--;
                }
                slots[slot_idx].in_use = false;

                if (shutdown) {
                    break;
                }
                if (has_pending_job && pending_viewport.generation_id > job_gen) {
                    ++stale_discarded_count;
                    continue;
                }

                latest_ready_slot = slot_idx;
                ready_cv.notify_all();
                continue;
            }

            lock.unlock();

            const bool completed = populate_slot_geometry(
                *ds,
                vp,
                is_dirty,
                slot_idx,
                stale_snapshot,
                slots[slot_idx],
                [this, job_gen]() noexcept {
                    return shutdown_flag.load(std::memory_order_relaxed) ||
                           latest_submitted_generation.load(std::memory_order_relaxed) > job_gen;
                }
            );

            lock.lock();
            slots[slot_idx].in_use = false;

            if (shutdown) {
                break;
            }

            const bool superseded =
                !completed || (has_pending_job && pending_viewport.generation_id > job_gen);
            if (superseded) {
                ++stale_discarded_count;
                continue;
            }

            slots[slot_idx].meta.stale_discarded_count = stale_discarded_count;
            has_last_async_vp = true;
            last_async_vp = vp;
            last_async_data_version = ds->data_version;
            latest_ready_slot = slot_idx;
            ready_cv.notify_all();
        }
    }
};

extern "C" {

TV_FOG_API uint32_t tv_fog_abi_version(void) {
    return TV_FOG_CORE_ABI_VERSION;
}

TV_FOG_API uint32_t tv_fog_h3_pin_major(void) {
    return TV_FOG_H3_PIN_MAJOR;
}

TV_FOG_API tv_fog_status_t tv_fog_buffer_alloc(size_t len, tv_fog_buffer_t* out_buf) {
    if (out_buf == nullptr) {
        return TV_FOG_ERR_INVALID_ARG;
    }
    out_buf->data = nullptr;
    out_buf->len = 0u;

    if (!traverse::fog::detail::validate_fog_buffer_len(len)) {
        return TV_FOG_ERR_INVALID_ARG;
    }

    auto* raw = static_cast<uint8_t*>(std::calloc(len, sizeof(uint8_t)));
    if (raw == nullptr) {
        return TV_FOG_ERR_OUT_OF_MEMORY;
    }

    out_buf->data = raw;
    out_buf->len = len;
    return TV_FOG_OK;
}

TV_FOG_API void tv_fog_buffer_free(tv_fog_buffer_t* buf) {
    if (buf == nullptr) {
        return;
    }
    if (buf->data != nullptr) {
        std::free(buf->data);
        buf->data = nullptr;
    }
    buf->len = 0u;
}

TV_FOG_API tv_fog_status_t tv_fog_prep_create(tv_fog_prep_t** out_handle) {
    if (out_handle == nullptr) {
        return TV_FOG_ERR_INVALID_ARG;
    }
    *out_handle = nullptr;
    try {
        *out_handle = new tv_fog_prep_t();
        traverse::fog::detail::log_mark_handle_created();
        TV_FOG_LOG_EMIT(
            TV_FOG_LOG_CH_PREP,
            TV_FOG_LOG_INFO,
            TV_FOG_EV_PREP_CREATE,
            static_cast<int32_t>(TV_FOG_OK));
        return TV_FOG_OK;
    } catch (const std::bad_alloc&) {
        return TV_FOG_ERR_OUT_OF_MEMORY;
    } catch (...) {
        return TV_FOG_ERR_INVALID_ARG;
    }
}

TV_FOG_API void tv_fog_prep_destroy(tv_fog_prep_t* handle) {
    if (handle == nullptr) {
        return;
    }
    try {
        delete handle;
        TV_FOG_LOG_EMIT(
            TV_FOG_LOG_CH_PREP,
            TV_FOG_LOG_INFO,
            TV_FOG_EV_PREP_DESTROY,
            static_cast<int32_t>(TV_FOG_OK));
    } catch (...) {
        // Never allow C++ exceptions to cross the C11 ABI boundary.
        return;
    }
}

TV_FOG_API tv_fog_status_t tv_fog_prep_set_explored_cells(
    tv_fog_prep_t* handle,
    const tv_fog_cell_input_t* cells,
    size_t count
) {
    if (handle == nullptr || (count > 0u && cells == nullptr)) {
        return TV_FOG_ERR_INVALID_ARG;
    }
    try {
        auto cell_index = traverse::fog::detail::build_cell_index(cells, count);
        const size_t built_cells = cell_index->cells.size();
        const size_t built_buckets = cell_index->buckets.size();
        {
            std::lock_guard<std::mutex> lock(handle->mutex);
            auto next = std::make_shared<traverse::fog::detail::PreparedDataset>();
            next->cell_index = std::move(cell_index);
            next->corridor_index = handle->dataset->corridor_index;
            next->data_version = handle->dataset->data_version + 1u;
            handle->dataset = std::move(next);
        }
        TV_FOG_LOG_EMIT(
            TV_FOG_LOG_CH_PREP,
            TV_FOG_LOG_DEBUG,
            TV_FOG_EV_DATASET_CELLS,
            static_cast<int32_t>(TV_FOG_OK),
            traverse::fog::detail::kv_u64(TV_FOG_KEY_CELL_COUNT, built_cells),
            traverse::fog::detail::kv_u64(TV_FOG_KEY_BUCKET_COUNT, built_buckets));
        return TV_FOG_OK;
    } catch (const std::bad_alloc&) {
        return TV_FOG_ERR_OUT_OF_MEMORY;
    } catch (...) {
        return TV_FOG_ERR_INVALID_ARG;
    }
}

TV_FOG_API tv_fog_status_t tv_fog_prep_set_corridors(
    tv_fog_prep_t* handle,
    const tv_fog_corridor_point_t* points,
    size_t count
) {
    if (handle == nullptr || (count > 0u && points == nullptr)) {
        return TV_FOG_ERR_INVALID_ARG;
    }
    try {
        auto corridor_index = traverse::fog::detail::build_corridor_index(points, count);
        const size_t built_capsules = corridor_index->capsules.size();
        const size_t built_buckets = corridor_index->buckets.size();
        {
            std::lock_guard<std::mutex> lock(handle->mutex);
            auto next = std::make_shared<traverse::fog::detail::PreparedDataset>();
            next->cell_index = handle->dataset->cell_index;
            next->corridor_index = std::move(corridor_index);
            next->data_version = handle->dataset->data_version + 1u;
            handle->dataset = std::move(next);
        }
        TV_FOG_LOG_EMIT(
            TV_FOG_LOG_CH_PREP,
            TV_FOG_LOG_DEBUG,
            TV_FOG_EV_DATASET_CORRIDORS,
            static_cast<int32_t>(TV_FOG_OK),
            traverse::fog::detail::kv_u64(TV_FOG_KEY_CAPSULE_COUNT, built_capsules),
            traverse::fog::detail::kv_u64(TV_FOG_KEY_BUCKET_COUNT, built_buckets));
        return TV_FOG_OK;
    } catch (const std::bad_alloc&) {
        return TV_FOG_ERR_OUT_OF_MEMORY;
    } catch (...) {
        return TV_FOG_ERR_INVALID_ARG;
    }
}

TV_FOG_API tv_fog_status_t tv_fog_prep_submit_viewport(
    tv_fog_prep_t* handle,
    const tv_fog_viewport_t* viewport
) {
    if (handle == nullptr || viewport == nullptr ||
        !traverse::fog::detail::is_valid_viewport(*viewport)) {
        return TV_FOG_ERR_INVALID_ARG;
    }
    try {
        {
            std::lock_guard<std::mutex> lock(handle->mutex);
            const uint64_t prev_gen =
                handle->latest_submitted_generation.load(std::memory_order_relaxed);
            if (viewport->generation_id < prev_gen) {
                ++handle->stale_discarded_count;
                const uint32_t drops = handle->stale_discarded_count;
                TV_FOG_LOG_EMIT(
                    TV_FOG_LOG_CH_PREP,
                    TV_FOG_LOG_DEBUG,
                    TV_FOG_EV_PREP_STALE_DROP,
                    static_cast<int32_t>(TV_FOG_ERR_STALE_GENERATION),
                    traverse::fog::detail::kv_u64(TV_FOG_KEY_STALE_DROPS, drops));
                return TV_FOG_ERR_STALE_GENERATION;
            }
            if (handle->has_pending_job &&
                viewport->generation_id > handle->pending_viewport.generation_id) {
                ++handle->stale_discarded_count;
            }
            handle->pending_viewport = *viewport;
            handle->has_pending_job = true;
            handle->latest_submitted_generation.store(
                viewport->generation_id, std::memory_order_release
            );
        }
        handle->job_cv.notify_one();
        return TV_FOG_OK;
    } catch (...) {
        return TV_FOG_ERR_INVALID_ARG;
    }
}

TV_FOG_API tv_fog_status_t tv_fog_prep_acquire_latest(
    tv_fog_prep_t* handle,
    tv_fog_geometry_t* out_geom
) {
    if (handle == nullptr || out_geom == nullptr) {
        return TV_FOG_ERR_INVALID_ARG;
    }
    std::memset(out_geom, 0, sizeof(*out_geom));
    out_geom->slot_index = traverse::fog::detail::kInvalidSlot;

    try {
        std::lock_guard<std::mutex> lock(handle->mutex);
        const uint32_t idx = handle->latest_ready_slot;
        if (idx == traverse::fog::detail::kInvalidSlot) {
            return TV_FOG_ERR_NO_BUFFER_READY;
        }
        auto& slot = handle->slots[idx];
        slot.refcount++;
        *out_geom = slot.meta;
        out_geom->slot_index = idx;
        return TV_FOG_OK;
    } catch (...) {
        return TV_FOG_ERR_INVALID_ARG;
    }
}

TV_FOG_API tv_fog_status_t tv_fog_prep_wait_latest(
    tv_fog_prep_t* handle,
    uint64_t min_generation_id,
    uint32_t timeout_ms,
    tv_fog_geometry_t* out_geom
) {
    if (handle == nullptr || out_geom == nullptr) {
        return TV_FOG_ERR_INVALID_ARG;
    }
    std::memset(out_geom, 0, sizeof(*out_geom));
    out_geom->slot_index = traverse::fog::detail::kInvalidSlot;

    try {
        std::unique_lock<std::mutex> lock(handle->mutex);
        const auto pred = [handle, min_generation_id]() noexcept {
            if (handle->shutdown) {
                return true;
            }
            const uint32_t idx = handle->latest_ready_slot;
            return idx != traverse::fog::detail::kInvalidSlot &&
                   handle->slots[idx].meta.generation_id >= min_generation_id;
        };

        if (!pred()) {
            handle->ready_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), pred);
        }

        const uint32_t idx = handle->latest_ready_slot;
        if (idx == traverse::fog::detail::kInvalidSlot ||
            handle->slots[idx].meta.generation_id < min_generation_id) {
            return TV_FOG_ERR_NO_BUFFER_READY;
        }

        auto& slot = handle->slots[idx];
        slot.refcount++;
        *out_geom = slot.meta;
        out_geom->slot_index = idx;
        return TV_FOG_OK;
    } catch (...) {
        return TV_FOG_ERR_INVALID_ARG;
    }
}

TV_FOG_API void tv_fog_prep_release_buffer(
    tv_fog_prep_t* handle,
    tv_fog_geometry_t* geom
) {
    if (handle == nullptr || geom == nullptr) {
        return;
    }
    try {
        bool should_notify = false;
        {
            std::lock_guard<std::mutex> lock(handle->mutex);
            const uint32_t idx = geom->slot_index;
            if (idx < traverse::fog::detail::kTotalSlotCount) {
                auto& slot = handle->slots[idx];
                if (slot.refcount > 0u) {
                    slot.refcount--;
                    if (slot.refcount == 0u && idx < traverse::fog::detail::kAsyncSlotCount) {
                        should_notify = true;
                    }
                }
            }
        }
        geom->cell_vertices_xyr = nullptr;
        geom->capsule_vertices = nullptr;
        geom->culled_cell_count = 0u;
        geom->culled_capsule_count = 0u;
        geom->slot_index = traverse::fog::detail::kInvalidSlot;

        if (should_notify) {
            handle->job_cv.notify_one();
        }
    } catch (...) {
        // Never allow exceptions across C11 ABI.
        return;
    }
}

TV_FOG_API tv_fog_status_t tv_fog_prep_prepare_sync(
    tv_fog_prep_t* handle,
    const tv_fog_viewport_t* viewport,
    tv_fog_geometry_t* out_geom
) {
    if (handle == nullptr || viewport == nullptr || out_geom == nullptr ||
        !traverse::fog::detail::is_valid_viewport(*viewport)) {
        return TV_FOG_ERR_INVALID_ARG;
    }
    std::memset(out_geom, 0, sizeof(*out_geom));
    out_geom->slot_index = traverse::fog::detail::kInvalidSlot;

    try {
        std::shared_ptr<const traverse::fog::detail::PreparedDataset> ds;
        uint32_t slot_idx = traverse::fog::detail::kInvalidSlot;
        bool is_dirty = true;
        uint32_t stale_snapshot = 0u;

        {
            std::lock_guard<std::mutex> lock(handle->mutex);
            for (uint32_t i = traverse::fog::detail::kAsyncSlotCount;
                 i < traverse::fog::detail::kTotalSlotCount; ++i) {
                if (!handle->slots[i].in_use && handle->slots[i].refcount == 0u) {
                    slot_idx = i;
                    handle->slots[i].in_use = true;
                    break;
                }
            }
            if (slot_idx == traverse::fog::detail::kInvalidSlot) {
                return TV_FOG_ERR_BUSY;
            }
            ds = handle->dataset;
            is_dirty = !handle->has_last_sync_vp ||
                       handle->last_sync_data_version != ds->data_version ||
                       !traverse::fog::detail::viewports_equal(handle->last_sync_vp, *viewport);
            stale_snapshot = handle->stale_discarded_count;
        }

        traverse::fog::detail::populate_slot_geometry(
            *ds,
            *viewport,
            is_dirty,
            slot_idx,
            stale_snapshot,
            handle->slots[slot_idx],
            []() noexcept { return false; }
        );

        {
            std::lock_guard<std::mutex> lock(handle->mutex);
            handle->slots[slot_idx].in_use = false;
            handle->slots[slot_idx].refcount++;
            handle->has_last_sync_vp = true;
            handle->last_sync_vp = *viewport;
            handle->last_sync_data_version = ds->data_version;
            *out_geom = handle->slots[slot_idx].meta;
            out_geom->slot_index = slot_idx;
        }
        TV_FOG_LOG_EMIT(
            TV_FOG_LOG_CH_PREP,
            TV_FOG_LOG_DEBUG,
            TV_FOG_EV_PREP_FRAME,
            static_cast<int32_t>(TV_FOG_OK),
            traverse::fog::detail::kv_u64(TV_FOG_KEY_CELL_COUNT, out_geom->culled_cell_count),
            traverse::fog::detail::kv_u64(TV_FOG_KEY_CAPSULE_COUNT, out_geom->culled_capsule_count),
            traverse::fog::detail::kv_u64(TV_FOG_KEY_PREP_US, out_geom->prep_time_us),
            traverse::fog::detail::kv_enum(TV_FOG_KEY_LOD_MODE, out_geom->lod_mode),
            traverse::fog::detail::kv_f64(TV_FOG_KEY_ZOOM, out_geom->zoom, TV_FOG_SENS_GEO),
            traverse::fog::detail::kv_f64(TV_FOG_KEY_ANCHOR_X, out_geom->anchor_mercator_x, TV_FOG_SENS_GEO));
        return TV_FOG_OK;
    } catch (const std::bad_alloc&) {
        return TV_FOG_ERR_OUT_OF_MEMORY;
    } catch (...) {
        return TV_FOG_ERR_INVALID_ARG;
    }
}

} // extern "C"
