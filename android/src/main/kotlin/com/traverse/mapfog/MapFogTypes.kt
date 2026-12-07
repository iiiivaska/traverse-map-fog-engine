package com.traverse.mapfog

import java.util.UUID

/**
 * Adaptive render-budget policy protecting battery life during handlebar HUD and pocket sessions.
 * Semantic 1:1 parity with Swift `RenderBudgetMode`.
 */
public enum class RenderBudgetMode(
    public val targetFramesPerSecond: Int,
    public val nativeCode: Int,
) {
    INTERACTIVE_60FPS(targetFramesPerSecond = 60, nativeCode = 0),
    HUD_CRUISE_20FPS(targetFramesPerSecond = 20, nativeCode = 1),
    BACKGROUND_0FPS(targetFramesPerSecond = 0, nativeCode = 2);

    public val allowsContinuousAnimation: Boolean
        get() = this == INTERACTIVE_60FPS
}

/**
 * Neutral RGBA tint matching the map/fog token bridge schema (`r, g, b, a` in `0f..1f`).
 */
public data class FogTintRgba(
    val r: Float,
    val g: Float,
    val b: Float,
    val a: Float = 1.0f,
) {
    public val clampedR: Float = r.coerceIn(0.0f, 1.0f)
    public val clampedG: Float = g.coerceIn(0.0f, 1.0f)
    public val clampedB: Float = b.coerceIn(0.0f, 1.0f)
    public val clampedA: Float = a.coerceIn(0.0f, 1.0f)

    public companion object {
        public val ATLAS_LIGHT_FOG: FogTintRgba = FogTintRgba(0.839216f, 0.862745f, 0.901961f, 0.780392f)
        public val ATLAS_DARK_FOG: FogTintRgba = FogTintRgba(0.043137f, 0.054902f, 0.078431f, 0.80f)
        public val SUNLIGHT_HUD_FOG: FogTintRgba = FogTintRgba(0.784314f, 0.815686f, 0.862745f, 0.721569f)
    }
}

/**
 * Visual configuration for the single-pass Fog of War composite.
 * Enforces ADR-002 opacity bounds (`0.70..0.85`) and forces static fog during active recording.
 */
public class FogVisualConfig(
    opacity: Double = 0.78,
    edgeSoftness: Double = 0.25,
    public val fogTintRgba: FogTintRgba = FogTintRgba.ATLAS_LIGHT_FOG,
    public val isRecordingActive: Boolean = false,
    shimmerEnabled: Boolean = false,
) {
    public val opacity: Double = opacity.coerceIn(MIN_OPACITY, MAX_OPACITY)
    public val edgeSoftness: Double = edgeSoftness.coerceIn(0.0, 1.0)
    public val requestedShimmerEnabled: Boolean = shimmerEnabled

    /** Effective shimmer flag: ALWAYS `false` while `isRecordingActive == true` (static fog). */
    public val shimmerEnabled: Boolean
        get() = if (isRecordingActive) false else requestedShimmerEnabled

    public fun withRecordingActive(active: Boolean): FogVisualConfig =
        FogVisualConfig(
            opacity = opacity,
            edgeSoftness = edgeSoftness,
            fogTintRgba = fogTintRgba,
            isRecordingActive = active,
            shimmerEnabled = requestedShimmerEnabled,
        )

    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is FogVisualConfig) return false
        return opacity == other.opacity &&
            edgeSoftness == other.edgeSoftness &&
            fogTintRgba == other.fogTintRgba &&
            isRecordingActive == other.isRecordingActive &&
            requestedShimmerEnabled == other.requestedShimmerEnabled
    }

    override fun hashCode(): Int {
        var result = opacity.hashCode()
        result = 31 * result + edgeSoftness.hashCode()
        result = 31 * result + fogTintRgba.hashCode()
        result = 31 * result + isRecordingActive.hashCode()
        result = 31 * result + requestedShimmerEnabled.hashCode()
        return result
    }

    public companion object {
        public const val MIN_OPACITY: Double = 0.70
        public const val MAX_OPACITY: Double = 0.85
    }
}

public data class GeoCoordinate(
    val latitude: Double,
    val longitude: Double,
) {
    public val clampedLatitude: Double = latitude.coerceIn(-90.0, 90.0)
    public val clampedLongitude: Double = longitude.coerceIn(-180.0, 180.0)
}

public data class GeoBoundingBox(
    val minLat: Double,
    val maxLat: Double,
    val minLon: Double,
    val maxLon: Double,
) {
    init {
        require(minLat <= maxLat) { "minLat ($minLat) must be <= maxLat ($maxLat)" }
        require(minLon <= maxLon) { "minLon ($minLon) must be <= maxLon ($maxLon)" }
    }
}

/**
 * 2.5D tilted camera pose (pitch strictly clamped to `0.0..60.0` degrees).
 */
public class CameraPose(
    public val center: GeoCoordinate,
    zoom: Double,
    public val bearingDeg: Double = 0.0,
    pitchDeg: Double = 0.0,
    public val buildings3DEnabled: Boolean = true,
    public val reliefEnabled: Boolean = false,
) {
    public val zoom: Double = zoom.coerceIn(0.0, 24.0)
    public val pitchDeg: Double = pitchDeg.coerceIn(MIN_PITCH_DEG, MAX_PITCH_DEG)

    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is CameraPose) return false
        return center == other.center &&
            zoom == other.zoom &&
            bearingDeg == other.bearingDeg &&
            pitchDeg == other.pitchDeg &&
            buildings3DEnabled == other.buildings3DEnabled &&
            reliefEnabled == other.reliefEnabled
    }

    override fun hashCode(): Int {
        var result = center.hashCode()
        result = 31 * result + zoom.hashCode()
        result = 31 * result + bearingDeg.hashCode()
        result = 31 * result + pitchDeg.hashCode()
        result = 31 * result + buildings3DEnabled.hashCode()
        result = 31 * result + reliefEnabled.hashCode()
        return result
    }

    public companion object {
        public const val MIN_PITCH_DEG: Double = 0.0
        public const val MAX_PITCH_DEG: Double = 60.0
    }
}

public data class StyledPolyline(
    val id: String,
    val coordinates: List<GeoCoordinate>,
    val strokeRgba: FogTintRgba,
    val widthDp: Double = 4.0,
    val dashed: Boolean = false,
    val zOrder: Int = 0,
)

public data class GeoMarker(
    val id: String,
    val coordinate: GeoCoordinate,
    val iconId: String,
    val tintRgba: FogTintRgba = FogTintRgba(1f, 1f, 1f, 1f),
    val rotationDeg: Double = 0.0,
    val zOrder: Int = 0,
)

public data class FogCellInput(
    val cellId: Long,
    val parentBucketId: Long,
    val centerLat: Double,
    val centerLon: Double,
    val radiusMeters: Float = 76.0f,
)

public data class FogCorridorPoint(
    val lat: Double,
    val lon: Double,
    val radiusMeters: Float = 50.0f,
    val isSegmentBreak: Boolean = false,
)

public enum class FogLodMode(public val nativeCode: Int) {
    CLUSTERS(0),
    DETAIL(1),
}

/**
 * Immutable Kotlin snapshot matching the C11 POD `tv_fog_geometry_t` payload handed across JNI
 * into isolated `libtraverse_mapfog_gl.so`.
 */
public data class FogGeometryBuffer(
    val generationId: Long,
    val anchorMercatorX: Double,
    val anchorMercatorY: Double,
    val zoom: Double,
    val cellVerticesXYR: FloatArray,
    val capsuleVertices: FloatArray,
    val culledCellCount: Int,
    val culledCapsuleCount: Int,
    val lodMode: FogLodMode,
    val isDirty: Boolean,
    val dataVersion: Long = 0L,
) {
    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is FogGeometryBuffer) return false
        return generationId == other.generationId &&
            anchorMercatorX == other.anchorMercatorX &&
            anchorMercatorY == other.anchorMercatorY &&
            zoom == other.zoom &&
            cellVerticesXYR.contentEquals(other.cellVerticesXYR) &&
            capsuleVertices.contentEquals(other.capsuleVertices) &&
            culledCellCount == other.culledCellCount &&
            culledCapsuleCount == other.culledCapsuleCount &&
            lodMode == other.lodMode &&
            isDirty == other.isDirty &&
            dataVersion == other.dataVersion
    }

    override fun hashCode(): Int {
        var result = generationId.hashCode()
        result = 31 * result + anchorMercatorX.hashCode()
        result = 31 * result + anchorMercatorY.hashCode()
        result = 31 * result + zoom.hashCode()
        result = 31 * result + cellVerticesXYR.contentHashCode()
        result = 31 * result + capsuleVertices.contentHashCode()
        result = 31 * result + culledCellCount
        result = 31 * result + culledCapsuleCount
        result = 31 * result + lodMode.hashCode()
        result = 31 * result + isDirty.hashCode()
        result = 31 * result + dataVersion.hashCode()
        return result
    }
}

public data class FogVisibilityMaskDescriptor(
    val width: Int,
    val height: Int,
    val resolutionScale: Double = 0.5,
    val generationId: Long,
    val anchorMercatorX: Double,
    val anchorMercatorY: Double,
    val zoom: Double,
    val pass1RenderCount: Long,
    val lastPass1Skipped: Boolean,
)

/**
 * Future-proof `v1.1` visibility mask interface (ADR-002 §2.2).
 */
public interface FogVisibilityProducer {
    public val producerId: UUID
    public val latestVisibilityMaskDescriptor: FogVisibilityMaskDescriptor?
}
