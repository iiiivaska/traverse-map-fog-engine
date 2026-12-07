package com.traverse.mapfog

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class MapEngineControllerTest {
    @Test
    fun visualConfigClampsOpacityAndForcesStaticFogWhileRecording() {
        val low = FogVisualConfig(opacity = 0.20, isRecordingActive = false, shimmerEnabled = true)
        assertEquals(0.70, low.opacity, 1e-6)
        assertTrue(low.shimmerEnabled)

        val recording = FogVisualConfig(opacity = 0.95, isRecordingActive = true, shimmerEnabled = true)
        assertEquals(0.85, recording.opacity, 1e-6)
        assertFalse(recording.shimmerEnabled)
        assertTrue(recording.requestedShimmerEnabled)
    }

    @Test
    fun pass1DirtySkipAndLifecycleRecoveryAcrossStyleReloadAndSurfaceRecreate() {
        MapEngineController(
            initialStyle = FogVisualConfig(opacity = 0.78, isRecordingActive = false, shimmerEnabled = true),
            initialBudget = RenderBudgetMode.INTERACTIVE_60FPS,
        ).use { controller ->
            controller.setRecordingActive(true)
            assertFalse(controller.fogStyle.shimmerEnabled)
            assertFalse(controller.shouldAnimateShimmer)
            assertEquals(RenderBudgetMode.HUD_CRUISE_20FPS, controller.renderBudget)

            val geom1 = FogGeometryBuffer(
                generationId = 1L,
                anchorMercatorX = 0.5371,
                anchorMercatorY = 0.3282,
                zoom = 14.0,
                cellVerticesXYR = floatArrayOf(0f, 0f, 0.0001f),
                capsuleVertices = floatArrayOf(0f, 0f, 0.0001f, 0.0001f, 0.00005f),
                culledCellCount = 1,
                culledCapsuleCount = 1,
                lodMode = FogLodMode.DETAIL,
                isDirty = true,
                dataVersion = 1L,
            )
            assertTrue(controller.updateFogGeometry(geom1, viewportWidthPx = 1080, viewportHeightPx = 2400))
            assertEquals(1L, controller.latestVisibilityMaskDescriptor?.pass1RenderCount)

            // Identical viewport + unchanged data -> dirty=false -> Pass 1 skips.
            val geom2 = geom1.copy(generationId = 2L, isDirty = false)
            assertFalse(controller.updateFogGeometry(geom2, viewportWidthPx = 1080, viewportHeightPx = 2400))
            assertEquals(1L, controller.latestVisibilityMaskDescriptor?.pass1RenderCount)
            assertEquals(true, controller.latestVisibilityMaskDescriptor?.lastPass1Skipped)

            // Regression: dirty generation superseded by clean generation with higher dataVersion -> Pass 1 MUST run.
            val geom3CleanHigherDataVersion = geom1.copy(generationId = 3L, isDirty = false, dataVersion = 2L)
            assertTrue(controller.updateFogGeometry(geom3CleanHigherDataVersion, viewportWidthPx = 1080, viewportHeightPx = 2400))
            assertEquals(2L, controller.latestVisibilityMaskDescriptor?.pass1RenderCount)

            // Regression: viewport moved A -> B with SAME dataVersion=2, dirty gen missed, clean gen delivered
            // (different anchor & culled cell set, isDirty=false) -> Pass 1 MUST upload and run!
            val geom4ViewportBCleanSameDataVersion = geom3CleanHigherDataVersion.copy(
                generationId = 4L,
                anchorMercatorX = 0.5385,
                anchorMercatorY = 0.3275,
                cellVerticesXYR = floatArrayOf(0f, 0f, 0.0001f, 0.0001f, 0.0001f, 0.0001f),
                culledCellCount = 2,
                isDirty = false,
                dataVersion = 2L,
            )
            assertTrue(controller.updateFogGeometry(geom4ViewportBCleanSameDataVersion, viewportWidthPx = 1080, viewportHeightPx = 2400))
            assertEquals(3L, controller.latestVisibilityMaskDescriptor?.pass1RenderCount)

            // Gate 8: style reload forces Pass 1 redraw even on clean geometry.
            controller.onStyleReloaded()
            assertTrue(controller.updateFogGeometry(geom4ViewportBCleanSameDataVersion, viewportWidthPx = 1080, viewportHeightPx = 2400))
            assertEquals(4L, controller.latestVisibilityMaskDescriptor?.pass1RenderCount)

            // Gate 8: surface recreate forces Pass 1 redraw & half-res FBO regeneration.
            controller.onSurfaceRecreated()
            assertTrue(controller.updateFogGeometry(geom4ViewportBCleanSameDataVersion, viewportWidthPx = 1080, viewportHeightPx = 2400))
            assertEquals(5L, controller.latestVisibilityMaskDescriptor?.pass1RenderCount)
            assertEquals(1L to 1L, controller.lifecycleCounts)
        }
    }

    @Test
    fun offscreenSnapshotRendererNeverMutatesLiveControllerMask() {
        MapEngineController().use { live ->
            val liveGeom = FogGeometryBuffer(
                generationId = 10L,
                anchorMercatorX = 0.5371,
                anchorMercatorY = 0.3282,
                zoom = 13.5,
                cellVerticesXYR = floatArrayOf(0f, 0f, 0.0001f, 0.0002f, 0.0002f, 0.0001f),
                capsuleVertices = floatArrayOf(),
                culledCellCount = 2,
                culledCapsuleCount = 0,
                lodMode = FogLodMode.DETAIL,
                isDirty = true,
                dataVersion = 1L,
            )
            assertTrue(live.updateFogGeometry(liveGeom, viewportWidthPx = 1080, viewportHeightPx = 2400))
            val before = live.latestVisibilityMaskDescriptor

            OffscreenFogSnapshotRenderer().use { offscreen ->
                assertNotEquals(offscreen.isolatedRendererId, live.producerId)
                val maskedGeom = liveGeom.copy(
                    generationId = 1L,
                    cellVerticesXYR = floatArrayOf(0f, 0f, 0.0001f),
                    culledCellCount = 1,
                )
                val result = offscreen.renderSnapshot(
                    maskedGeometry = maskedGeom,
                    visualConfig = FogVisualConfig(isRecordingActive = false, shimmerEnabled = true),
                    viewportWidthPx = 1080,
                    viewportHeightPx = 1080,
                )
                assertEquals(1, result.culledCellCount)
                assertEquals(540, result.maskWidth)
                assertFalse(result.effectiveVisualConfig.shimmerEnabled)
                // Headless JVM has no Android EGL/GLES context: pass1Executed must honestly report false.
                assertEquals(FogLayerNative.isNativeAvailable(), result.renderedOnGles)
                assertEquals(result.renderedOnGles, result.pass1Executed)
                assertEquals(before, live.latestVisibilityMaskDescriptor)
            }
        }
    }

    @Test
    fun mapLibreLogClampEnforcesReleaseErrorFloorAndDropsRawUrls() {
        val captured = mutableListOf<Triple<Int, Int, Int>>()
        MapLibreLogClamp.configure(MapLibreLogProfile.RELEASE) { sev, cat, status ->
            captured.add(Triple(sev, cat, status))
        }
        MapLibreLogClamp.dispatch(
            MapLibreLogClamp.SEVERITY_INFO,
            "Loading tile https://tiles.example/14/8801/5374.pbf",
        )
        MapLibreLogClamp.dispatch(
            MapLibreLogClamp.SEVERITY_WARN,
            "Slow tile 14/8801/5374",
        )
        assertTrue(captured.isEmpty())

        MapLibreLogClamp.dispatch(
            MapLibreLogClamp.SEVERITY_ERROR,
            "Failed to fetch tile https://tiles.example/14/8801/5374.pbf",
            404,
        )
        assertEquals(1, captured.size)
        assertEquals(Triple(MapLibreLogClamp.SEVERITY_ERROR, MapLibreLogClamp.CATEGORY_TILE, 404), captured[0])
    }
}
