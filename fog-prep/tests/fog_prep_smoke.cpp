#include "tv_fog_core.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#define REQUIRE(cond, msg)                                                   \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__,   \
                         (msg));                                             \
            return EXIT_FAILURE;                                             \
        }                                                                    \
    } while (0)

int run_fog_smoke() {
    REQUIRE(tv_fog_abi_version() == TV_FOG_CORE_ABI_VERSION, "ABI version mismatch");
    REQUIRE(tv_fog_h3_pin_major() == 4u, "H3 pin major mismatch");

    tv_fog_buffer_t buf{};
    REQUIRE(tv_fog_buffer_alloc(96, &buf) == TV_FOG_OK && buf.data != nullptr && buf.len == 96,
            "Buffer allocation failed");
    tv_fog_buffer_free(&buf);
    REQUIRE(buf.data == nullptr && buf.len == 0, "Buffer free did not reset fields");

    // Create isolated worker-thread fog-prep instance.
    tv_fog_prep_t* prep = nullptr;
    REQUIRE(tv_fog_prep_create(&prep) == TV_FOG_OK && prep != nullptr, "tv_fog_prep_create failed");

    // Synthetic cells inside Berlin Tiergarten bbox [52.500..52.530, 13.330..13.390].
    std::vector<tv_fog_cell_input_t> cells = {
        {1001u, 7001u, 52.5145, 13.3501, 76.0f, 0u},
        {1002u, 7001u, 52.5150, 13.3510, 76.0f, 0u},
        {1003u, 7002u, 52.5260, 13.3850, 76.0f, 0u},
    };
    REQUIRE(tv_fog_prep_set_explored_cells(prep, cells.data(), cells.size()) == TV_FOG_OK,
            "set_explored_cells failed");

    std::vector<tv_fog_corridor_point_t> corridor = {
        {52.5140, 13.3490, 50.0f, 1u},
        {52.5148, 13.3505, 50.0f, 0u},
        {52.5156, 13.3520, 50.0f, 0u},
    };
    REQUIRE(tv_fog_prep_set_corridors(prep, corridor.data(), corridor.size()) == TV_FOG_OK,
            "set_corridors failed");

    // 1. Sync detail viewport (z14) culls out cell 1003.
    tv_fog_viewport_t vp_detail{
        52.5120, 52.5170, 13.3470, 13.3550, 14.0, 60.0f, 0.10f, 1u
    };
    tv_fog_geometry_t geom{};
    REQUIRE(tv_fog_prep_prepare_sync(prep, &vp_detail, &geom) == TV_FOG_OK, "prepare_sync detail failed");
    REQUIRE(geom.lod_mode == TV_FOG_LOD_DETAIL, "Expected LOD_DETAIL at z14");
    REQUIRE(geom.culled_cell_count == 2u, "Expected 2 culled cells in sub-viewport");
    REQUIRE(geom.culled_capsule_count >= 1u, "Expected corridor capsules in detail LOD");
    REQUIRE(geom.dirty == 1u, "First viewport preparation must be dirty");
    REQUIRE(geom.cell_vertices_xyr != nullptr && geom.capsule_vertices != nullptr,
            "Expected non-null packed geometry pointers");
    tv_fog_prep_release_buffer(prep, &geom);

    // 2. Identical viewport + unchanged data -> dirty == 0 (Pass 1 skip).
    vp_detail.generation_id = 2u;
    REQUIRE(tv_fog_prep_prepare_sync(prep, &vp_detail, &geom) == TV_FOG_OK,
            "Second prepare_sync failed");
    REQUIRE(geom.dirty == 0u, "Unchanged viewport + dataset must report dirty == 0");
    tv_fog_prep_release_buffer(prep, &geom);

    // 3. Low-zoom viewport (z8) switches to LOD_CLUSTERS (aggregated parent buckets, 0 capsules).
    tv_fog_viewport_t vp_cluster{
        52.5000, 52.5300, 13.3300, 13.3900, 8.0, 0.0f, 0.10f, 3u
    };
    REQUIRE(tv_fog_prep_prepare_sync(prep, &vp_cluster, &geom) == TV_FOG_OK,
            "prepare_sync cluster failed");
    REQUIRE(geom.lod_mode == TV_FOG_LOD_CLUSTERS, "Expected LOD_CLUSTERS at z8");
    REQUIRE(geom.culled_cell_count == 2u, "Expected 2 parent bucket clusters (7001 and 7002)");
    REQUIRE(geom.culled_capsule_count == 0u, "Expected 0 corridor capsules in LOD_CLUSTERS");
    REQUIRE(geom.dirty == 1u, "Changed zoom must report dirty == 1");
    tv_fog_prep_release_buffer(prep, &geom);

    // 4. Async worker submission & wait.
    tv_fog_viewport_t vp_async{
        52.5120, 52.5170, 13.3470, 13.3550, 13.0, 45.0f, 0.15f, 10u
    };
    REQUIRE(tv_fog_prep_submit_viewport(prep, &vp_async) == TV_FOG_OK, "submit_viewport failed");
    REQUIRE(tv_fog_prep_wait_latest(prep, 10u, 2000u, &geom) == TV_FOG_OK, "wait_latest failed");
    REQUIRE(geom.generation_id == 10u, "Expected generation 10");
    REQUIRE(geom.culled_cell_count == 2u, "Expected 2 culled cells on worker");
    tv_fog_prep_release_buffer(prep, &geom);

    // 5. Out-of-order stale generation submission must be rejected cleanly.
    tv_fog_viewport_t vp_stale = vp_async;
    vp_stale.generation_id = 5u;
    REQUIRE(tv_fog_prep_submit_viewport(prep, &vp_stale) == TV_FOG_ERR_STALE_GENERATION,
            "Expected TV_FOG_ERR_STALE_GENERATION for out-of-order viewport");

    // 6. Antimeridian regression test: corridor crossing +/-180 deg splits at world boundary
    //    and MUST NOT emit a globe-spanning capsule visible at Greenwich (lon ~ 0).
    std::vector<tv_fog_corridor_point_t> antimeridian_corridor = {
        {0.0, 179.999, 50.0f, 1u},
        {0.0, -179.999, 50.0f, 0u},
    };
    REQUIRE(tv_fog_prep_set_corridors(prep, antimeridian_corridor.data(), antimeridian_corridor.size()) == TV_FOG_OK,
            "set_corridors antimeridian failed");

    tv_fog_viewport_t vp_greenwich{-1.0, 1.0, -1.0, 1.0, 12.0, 0.0f, 0.10f, 20u};
    REQUIRE(tv_fog_prep_prepare_sync(prep, &vp_greenwich, &geom) == TV_FOG_OK,
            "prepare_sync Greenwich failed");
    REQUIRE(geom.culled_capsule_count == 0u,
            "Antimeridian corridor must NOT leak a globe-spanning capsule into Greenwich viewport");
    tv_fog_prep_release_buffer(prep, &geom);

    tv_fog_viewport_t vp_east_edge{-0.05, 0.05, 179.95, 180.0, 12.0, 0.0f, 0.05f, 21u};
    REQUIRE(tv_fog_prep_prepare_sync(prep, &vp_east_edge, &geom) == TV_FOG_OK,
            "prepare_sync east antimeridian failed");
    REQUIRE(geom.culled_capsule_count == 1u,
            "Expected 1 split capsule on east side of antimeridian");
    tv_fog_prep_release_buffer(prep, &geom);

    tv_fog_viewport_t vp_west_edge{-0.05, 0.05, -180.0, -179.95, 12.0, 0.0f, 0.05f, 22u};
    REQUIRE(tv_fog_prep_prepare_sync(prep, &vp_west_edge, &geom) == TV_FOG_OK,
            "prepare_sync west antimeridian failed");
    REQUIRE(geom.culled_capsule_count == 1u,
            "Expected 1 split capsule on west side of antimeridian");
    tv_fog_prep_release_buffer(prep, &geom);

    tv_fog_prep_destroy(prep);

    std::printf("fog-prep standalone smoke: PASS (ABI=%u, H3=%u)\n",
                tv_fog_abi_version(), tv_fog_h3_pin_major());
    return EXIT_SUCCESS;
}

int main() {
    try {
        return run_fog_smoke();
    } catch (...) {
        std::fprintf(stderr, "fog_prep_smoke: uncaught exception\n");
        return EXIT_FAILURE;
    }
}
