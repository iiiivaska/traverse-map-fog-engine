package com.traverse.mapfog

import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Internal bounds-checked JNI bridge into isolated `libtraverse_mapfog_gl.so`
 * (`android-jni-security` & ADR-005 §3.1 compliant).
 *
 * - All `external` methods are `private`; raw native pointers never escape this package.
 * - Geometry floats cross strictly via `ByteBuffer.allocateDirect(...)` (flat C11 POD).
 * - Preserved under R8 via `consumer-rules.pro`.
 */
internal object FogLayerNative {
    fun isNativeAvailable(): Boolean = NativeLoader.ensureGlAdapterLoaded()

    fun createSharedState(): Long {
        if (!isNativeAvailable()) return 0L
        return nativeCreateSharedState()
    }

    fun destroySharedState(stateHandle: Long) {
        if (stateHandle == 0L || !isNativeAvailable()) return
        nativeDestroySharedState(stateHandle)
    }

    fun createCustomLayerHost(stateHandle: Long): Long {
        if (stateHandle == 0L || !isNativeAvailable()) return 0L
        return nativeCreateCustomLayerHost(stateHandle)
    }

    fun uploadGeometry(stateHandle: Long, buffer: FogGeometryBuffer): Boolean {
        if (stateHandle == 0L || !isNativeAvailable()) return false
        val cellBytes = toDirectFloatBuffer(buffer.cellVerticesXYR, buffer.culledCellCount * 3)
        val capBytes = toDirectFloatBuffer(buffer.capsuleVertices, buffer.culledCapsuleCount * 5)
        return nativeUploadGeometry(
            stateHandle = stateHandle,
            generationId = buffer.generationId,
            dataVersion = buffer.dataVersion,
            anchorX = buffer.anchorMercatorX,
            anchorY = buffer.anchorMercatorY,
            zoom = buffer.zoom,
            lodMode = buffer.lodMode.nativeCode,
            dirty = buffer.isDirty,
            cellBuffer = cellBytes,
            cellCount = buffer.culledCellCount,
            capsuleBuffer = capBytes,
            capsuleCount = buffer.culledCapsuleCount,
        )
    }

    fun updateStyle(stateHandle: Long, style: FogVisualConfig, budget: RenderBudgetMode) {
        if (stateHandle == 0L || !isNativeAvailable()) return
        nativeUpdateStyle(
            stateHandle = stateHandle,
            r = style.fogTintRgba.clampedR,
            g = style.fogTintRgba.clampedG,
            b = style.fogTintRgba.clampedB,
            a = style.fogTintRgba.clampedA,
            opacity = style.opacity.toFloat(),
            edgeSoftness = style.edgeSoftness.toFloat(),
            shimmerEnabled = style.shimmerEnabled && budget.allowsContinuousAnimation,
            budgetMode = budget.nativeCode,
        )
    }

    fun notifyStyleReload(stateHandle: Long) {
        if (stateHandle == 0L || !isNativeAvailable()) return
        nativeNotifyStyleReload(stateHandle)
    }

    fun notifySurfaceRecreate(stateHandle: Long) {
        if (stateHandle == 0L || !isNativeAvailable()) return
        nativeNotifySurfaceRecreate(stateHandle)
    }

    fun renderOffscreenPass1(
        stateHandle: Long,
        viewportWidthPx: Int,
        viewportHeightPx: Int,
        viewport: GeoBoundingBox,
    ): Boolean {
        if (stateHandle == 0L || !isNativeAvailable()) return false
        return nativeRenderOffscreenPass1(
            stateHandle = stateHandle,
            viewportWidthPx = viewportWidthPx,
            viewportHeightPx = viewportHeightPx,
            minLat = viewport.minLat,
            maxLat = viewport.maxLat,
            minLon = viewport.minLon,
            maxLon = viewport.maxLon,
        )
    }

    fun getLifecycleStats(stateHandle: Long): LongArray {
        if (stateHandle == 0L || !isNativeAvailable()) return LongArray(6)
        return nativeGetLifecycleStats(stateHandle)
    }

    private fun toDirectFloatBuffer(values: FloatArray, expectedFloats: Int): ByteBuffer? {
        if (expectedFloats <= 0) return null
        require(values.size >= expectedFloats) {
            "Geometry array size (${values.size}) is smaller than expected ($expectedFloats)"
        }
        val buf = ByteBuffer.allocateDirect(expectedFloats * Float.SIZE_BYTES)
            .order(ByteOrder.nativeOrder())
        buf.asFloatBuffer().put(values, 0, expectedFloats)
        buf.rewind()
        return buf
    }

    @JvmStatic
    private external fun nativeCreateSharedState(): Long

    @JvmStatic
    private external fun nativeDestroySharedState(stateHandle: Long)

    @JvmStatic
    private external fun nativeCreateCustomLayerHost(stateHandle: Long): Long

    @JvmStatic
    private external fun nativeUploadGeometry(
        stateHandle: Long,
        generationId: Long,
        dataVersion: Long,
        anchorX: Double,
        anchorY: Double,
        zoom: Double,
        lodMode: Int,
        dirty: Boolean,
        cellBuffer: ByteBuffer?,
        cellCount: Int,
        capsuleBuffer: ByteBuffer?,
        capsuleCount: Int,
    ): Boolean

    @JvmStatic
    private external fun nativeUpdateStyle(
        stateHandle: Long,
        r: Float,
        g: Float,
        b: Float,
        a: Float,
        opacity: Float,
        edgeSoftness: Float,
        shimmerEnabled: Boolean,
        budgetMode: Int,
    )

    @JvmStatic
    private external fun nativeNotifyStyleReload(stateHandle: Long)

    @JvmStatic
    private external fun nativeNotifySurfaceRecreate(stateHandle: Long)

    @JvmStatic
    private external fun nativeRenderOffscreenPass1(
        stateHandle: Long,
        viewportWidthPx: Int,
        viewportHeightPx: Int,
        minLat: Double,
        maxLat: Double,
        minLon: Double,
        maxLon: Double,
    ): Boolean

    @JvmStatic
    private external fun nativeGetLifecycleStats(stateHandle: Long): LongArray
}
