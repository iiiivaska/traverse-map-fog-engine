package com.traverse.mapfog

import org.maplibre.android.camera.CameraPosition
import org.maplibre.android.camera.CameraUpdateFactory
import org.maplibre.android.geometry.LatLng
import org.maplibre.android.maps.MapLibreMap
import org.maplibre.android.maps.MapLibreMapOptions
import org.maplibre.android.maps.Style
import org.maplibre.android.style.layers.CustomLayer
import java.util.UUID

/**
 * Primary Android controller for `packages/map-fog-engine` (`org.maplibre.gl:android-sdk-opengl:13.8.0`
 * + isolated `libtraverse_mapfog_gl.so`, ADR-001 §6.2 & ADR-002 §2.1–2.2).
 *
 * - Locks `SurfaceView` (`textureMode(false)`) as the default for handlebar HUD battery & stability (#34).
 * - Owns a UAF-safe `FogSharedState` JNI handle decoupled from MapLibre's render-thread `CustomLayerHost`.
 * - Enforces Pass 1 dirty-flag skipping, static fog during active recording, and Gate 8 lifecycle recovery
 *   across `styleReload` and `surfaceRecreate`.
 */
public class MapEngineController(
    initialStyle: FogVisualConfig = FogVisualConfig(),
    initialBudget: RenderBudgetMode = RenderBudgetMode.INTERACTIVE_60FPS,
    initialCamera: CameraPose = CameraPose(
        center = GeoCoordinate(52.515, 13.360),
        zoom = 13.0,
        pitchDeg = 0.0,
    ),
) : FogVisibilityProducer, AutoCloseable {
    public override val producerId: UUID = UUID.randomUUID()

    private val lock = Any()
    private var sharedStateHandle: Long = FogLayerNative.createSharedState()
    private var closed: Boolean = false

    private var mapLibreMap: MapLibreMap? = null
    private var attachedLayerId: String? = null

    private var fogStyleValue: FogVisualConfig = initialStyle
    private var renderBudgetValue: RenderBudgetMode = initialBudget
    private var cameraPoseValue: CameraPose = initialCamera
    private var polylinesValue: List<StyledPolyline> = emptyList()
    private var markersValue: List<GeoMarker> = emptyList()

    private data class GeometryContentSignature(
        val anchorMercatorX: Double,
        val anchorMercatorY: Double,
        val zoom: Double,
        val lodMode: FogLodMode,
        val culledCellCount: Int,
        val culledCapsuleCount: Int,
        val dataVersion: Long,
    )

    private var lastMaskWidth: Int = 0
    private var lastMaskHeight: Int = 0
    private var lastRenderedGeneration: Long = Long.MIN_VALUE
    private var lastUploadedSignature: GeometryContentSignature? = null
    private var forceNextPass1: Boolean = true
    private var pass1RenderCount: Long = 0L
    private var styleReloadCount: Long = 0L
    private var surfaceRecreateCount: Long = 0L
    private var latestDescriptorValue: FogVisibilityMaskDescriptor? = null

    init {
        FogLayerNative.updateStyle(sharedStateHandle, fogStyleValue, renderBudgetValue)
    }

    public override val latestVisibilityMaskDescriptor: FogVisibilityMaskDescriptor?
        get() = synchronized(lock) { latestDescriptorValue }

    public val fogStyle: FogVisualConfig
        get() = synchronized(lock) { fogStyleValue }

    public val renderBudget: RenderBudgetMode
        get() = synchronized(lock) { renderBudgetValue }

    public val cameraPose: CameraPose
        get() = synchronized(lock) { cameraPoseValue }

    public val polylines: List<StyledPolyline>
        get() = synchronized(lock) { polylinesValue }

    public val markers: List<GeoMarker>
        get() = synchronized(lock) { markersValue }

    public val shouldAnimateShimmer: Boolean
        get() = synchronized(lock) {
            fogStyleValue.shimmerEnabled && renderBudgetValue.allowsContinuousAnimation
        }

    public val effectiveTargetFps: Int
        get() = synchronized(lock) { renderBudgetValue.targetFramesPerSecond }

    public val lifecycleCounts: Pair<Long, Long>
        get() = synchronized(lock) { styleReloadCount to surfaceRecreateCount }

    /**
     * Attaches the Fog of War `CustomLayer` to a loaded MapLibre GLES style above roads and
     * 3D `fill-extrusion` buildings (`aboveLayerId = "buildings-3d"` when present).
     */
    public fun attachToMap(
        map: MapLibreMap,
        style: Style,
        layerId: String = DEFAULT_FOG_LAYER_ID,
        aboveLayerId: String? = DEFAULT_BUILDINGS_LAYER_ID,
    ) {
        synchronized(lock) {
            check(!closed) { "MapEngineController is closed" }
            mapLibreMap = map
            attachedLayerId = layerId

            if (style.getLayer(layerId) != null) {
                style.removeLayer(layerId)
            }
            val hostPtr = FogLayerNative.createCustomLayerHost(sharedStateHandle)
            if (hostPtr != 0L) {
                val layer = CustomLayer(layerId, hostPtr)
                if (aboveLayerId != null && style.getLayer(aboveLayerId) != null) {
                    style.addLayerAbove(layer, aboveLayerId)
                } else {
                    style.addLayer(layer)
                }
            }
            forceNextPass1 = true
            FogLayerNative.updateStyle(sharedStateHandle, fogStyleValue, renderBudgetValue)
        }
    }

    /**
     * Handles Gate 8 `styleReload`: marks R8 cache dirty, re-attaches the custom layer if a map
     * is bound, and forces Pass 1 redraw on the next frame.
     */
    public fun onStyleReloaded(style: Style? = null) {
        synchronized(lock) {
            styleReloadCount += 1L
            forceNextPass1 = true
            FogLayerNative.notifyStyleReload(sharedStateHandle)
            val map = mapLibreMap
            val layerId = attachedLayerId ?: DEFAULT_FOG_LAYER_ID
            if (map != null && style != null) {
                attachToMap(map, style, layerId = layerId)
            }
        }
    }

    /**
     * Handles Gate 8 `surfaceRecreate` / EGL context loss: zeroes native GL object state via
     * shared state and forces full Pass 1 half-res `GL_R8` FBO regeneration.
     */
    public fun onSurfaceRecreated() {
        synchronized(lock) {
            surfaceRecreateCount += 1L
            forceNextPass1 = true
            lastMaskWidth = 0
            lastMaskHeight = 0
            FogLayerNative.notifySurfaceRecreate(sharedStateHandle)
        }
    }

    /**
     * Uploads CPU-culled corridor capsules & explored cells to isolated `libtraverse_mapfog_gl.so`
     * over flat POD `DirectByteBuffer`s strictly on dirty-flag.
     *
     * Returns `true` if Pass 1 executed/scheduled, `false` if skipped because unchanged.
     */
    public fun updateFogGeometry(
        buffer: FogGeometryBuffer,
        dirtyRegion: GeoBoundingBox? = null,
        viewportWidthPx: Int = 1080,
        viewportHeightPx: Int = 2400,
    ): Boolean {
        _unused(dirtyRegion)
        synchronized(lock) {
            check(!closed) { "MapEngineController is closed" }
            val halfW = (viewportWidthPx / 2).coerceAtLeast(1)
            val halfH = (viewportHeightPx / 2).coerceAtLeast(1)
            val sizeChanged = (halfW != lastMaskWidth || halfH != lastMaskHeight)
            val signature = GeometryContentSignature(
                anchorMercatorX = buffer.anchorMercatorX,
                anchorMercatorY = buffer.anchorMercatorY,
                zoom = buffer.zoom,
                lodMode = buffer.lodMode,
                culledCellCount = buffer.culledCellCount,
                culledCapsuleCount = buffer.culledCapsuleCount,
                dataVersion = buffer.dataVersion,
            )
            val contentChanged = (lastUploadedSignature != signature)
            val newDirtyGeometry = buffer.isDirty && (buffer.generationId != lastRenderedGeneration)
            val needsPass1 = forceNextPass1 || sizeChanged || contentChanged || newDirtyGeometry

            if (!needsPass1) {
                latestDescriptorValue = FogVisibilityMaskDescriptor(
                    width = halfW,
                    height = halfH,
                    resolutionScale = 0.5,
                    generationId = buffer.generationId,
                    anchorMercatorX = buffer.anchorMercatorX,
                    anchorMercatorY = buffer.anchorMercatorY,
                    zoom = buffer.zoom,
                    pass1RenderCount = pass1RenderCount,
                    lastPass1Skipped = true,
                )
                return false
            }

            FogLayerNative.uploadGeometry(sharedStateHandle, buffer)
            lastMaskWidth = halfW
            lastMaskHeight = halfH
            lastRenderedGeneration = buffer.generationId
            lastUploadedSignature = signature
            forceNextPass1 = false
            pass1RenderCount += 1L

            latestDescriptorValue = FogVisibilityMaskDescriptor(
                width = halfW,
                height = halfH,
                resolutionScale = 0.5,
                generationId = buffer.generationId,
                anchorMercatorX = buffer.anchorMercatorX,
                anchorMercatorY = buffer.anchorMercatorY,
                zoom = buffer.zoom,
                pass1RenderCount = pass1RenderCount,
                lastPass1Skipped = false,
            )

            if (renderBudgetValue != RenderBudgetMode.BACKGROUND_0FPS) {
                mapLibreMap?.triggerRepaint()
            }
            return true
        }
    }

    public fun setFogStyle(style: FogVisualConfig) {
        synchronized(lock) {
            fogStyleValue = style
            FogLayerNative.updateStyle(sharedStateHandle, fogStyleValue, renderBudgetValue)
        }
    }

    public fun setRecordingActive(active: Boolean) {
        synchronized(lock) {
            fogStyleValue = fogStyleValue.withRecordingActive(active)
            if (active && renderBudgetValue == RenderBudgetMode.INTERACTIVE_60FPS) {
                renderBudgetValue = RenderBudgetMode.HUD_CRUISE_20FPS
            }
            FogLayerNative.updateStyle(sharedStateHandle, fogStyleValue, renderBudgetValue)
        }
    }

    public fun setRenderBudget(mode: RenderBudgetMode) {
        synchronized(lock) {
            renderBudgetValue = mode
            FogLayerNative.updateStyle(sharedStateHandle, fogStyleValue, renderBudgetValue)
        }
    }

    public fun setOverlays(polylines: List<StyledPolyline>, markers: List<GeoMarker>) {
        synchronized(lock) {
            polylinesValue = polylines.toList()
            markersValue = markers.toList()
        }
    }

    public fun setCamera(pose: CameraPose, animated: Boolean = true) {
        synchronized(lock) {
            cameraPoseValue = pose
            val map = mapLibreMap ?: return
            val position = CameraPosition.Builder()
                .target(LatLng(pose.center.clampedLatitude, pose.center.clampedLongitude))
                .zoom(pose.zoom)
                .bearing(pose.bearingDeg)
                .tilt(pose.pitchDeg)
                .build()
            val update = CameraUpdateFactory.newCameraPosition(position)
            if (animated) {
                map.animateCamera(update)
            } else {
                map.moveCamera(update)
            }
        }
    }

    public override fun close() {
        synchronized(lock) {
            if (closed) return
            closed = true
            mapLibreMap = null
            FogLayerNative.destroySharedState(sharedStateHandle)
            sharedStateHandle = 0L
        }
    }

    private fun _unused(@Suppress("UNUSED_PARAMETER") ignored: Any?) {}

    public companion object {
        public const val DEFAULT_FOG_LAYER_ID: String = "traverse-fog-of-war-layer"
        public const val DEFAULT_BUILDINGS_LAYER_ID: String = "buildings-3d"

        /**
         * Returns locked `SurfaceView` MapLibre options per Pre-Code Gate #34 (`textureMode = false`).
         */
        public fun defaultSurfaceViewOptions(): MapLibreMapOptions =
            MapLibreMapOptions().textureMode(false)
    }
}
