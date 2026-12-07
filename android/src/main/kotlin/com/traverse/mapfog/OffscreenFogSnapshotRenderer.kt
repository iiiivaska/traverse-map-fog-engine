package com.traverse.mapfog

import java.util.UUID

public data class OffscreenFogSnapshotResult(
    val isolatedRendererId: UUID,
    val generationId: Long,
    val maskWidth: Int,
    val maskHeight: Int,
    val effectiveVisualConfig: FogVisualConfig,
    val culledCellCount: Int,
    val culledCapsuleCount: Int,
    val renderedOnGles: Boolean,
    val pass1Executed: Boolean,
)

/**
 * Strictly isolated offscreen snapshot/postcard renderer (ADR-005 §2.2).
 *
 * Security & Privacy Invariant:
 * - Owns its own isolated `FogSharedState` native handle and creates a dedicated non-shared
 *   EGL Pbuffer / GLESv3 context (`EGL_NO_CONTEXT` share) per offscreen Pass 1 render.
 * - Takes ZERO reference to any live `MapEngineController` or live `FogVisibilityProducer`.
 * - Never reads, aliases, or mutates the personal live `GL_R8` texture cache.
 */
public class OffscreenFogSnapshotRenderer : AutoCloseable {
    public val isolatedRendererId: UUID = UUID.randomUUID()

    private val lock = Any()
    private var isolatedStateHandle: Long = FogLayerNative.createSharedState()
    private var closed: Boolean = false
    private var nextGenerationId: Long = 0L

    public fun renderSnapshot(
        maskedGeometry: FogGeometryBuffer,
        viewport: GeoBoundingBox = GeoBoundingBox(
            minLat = 52.500,
            maxLat = 52.530,
            minLon = 13.330,
            maxLon = 13.390,
        ),
        visualConfig: FogVisualConfig = FogVisualConfig(),
        viewportWidthPx: Int = 1080,
        viewportHeightPx: Int = 1080,
    ): OffscreenFogSnapshotResult = synchronized(lock) {
        check(!closed) { "OffscreenFogSnapshotRenderer is closed" }
        nextGenerationId += 1L

        // Postcards are strictly static (shimmer disabled).
        val staticStyle = visualConfig.withRecordingActive(true)
        FogLayerNative.updateStyle(isolatedStateHandle, staticStyle, RenderBudgetMode.HUD_CRUISE_20FPS)

        val stampedGeometry = maskedGeometry.copy(
            generationId = nextGenerationId,
            isDirty = true,
        )
        val uploaded = FogLayerNative.uploadGeometry(isolatedStateHandle, stampedGeometry)
        val pass1Ran = uploaded && FogLayerNative.renderOffscreenPass1(
            stateHandle = isolatedStateHandle,
            viewportWidthPx = viewportWidthPx,
            viewportHeightPx = viewportHeightPx,
            viewport = viewport,
        )

        val halfW = (viewportWidthPx / 2).coerceAtLeast(1)
        val halfH = (viewportHeightPx / 2).coerceAtLeast(1)

        OffscreenFogSnapshotResult(
            isolatedRendererId = isolatedRendererId,
            generationId = nextGenerationId,
            maskWidth = halfW,
            maskHeight = halfH,
            effectiveVisualConfig = staticStyle,
            culledCellCount = stampedGeometry.culledCellCount,
            culledCapsuleCount = stampedGeometry.culledCapsuleCount,
            renderedOnGles = pass1Ran,
            pass1Executed = pass1Ran,
        )
    }

    public override fun close() {
        synchronized(lock) {
            if (closed) return
            closed = true
            FogLayerNative.destroySharedState(isolatedStateHandle)
            isolatedStateHandle = 0L
        }
    }
}
