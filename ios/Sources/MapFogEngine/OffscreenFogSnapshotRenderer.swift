import CFogPrep
import Foundation

/// Immutable result emitted by `OffscreenFogSnapshotRenderer`.
public struct OffscreenFogSnapshotResult: Sendable, Equatable {
    public let isolatedRendererId: UUID
    public let geometry: FogGeometryBuffer
    public let maskWidth: Int
    public let maskHeight: Int
    public let effectiveVisualConfig: FogVisualConfig
    public let renderedOnMetal: Bool
    public let pass1Executed: Bool
}

/// Strictly isolated offscreen renderer for masked postcard / share exports (ADR-005 §2.2).
///
/// Security & Privacy Invariant:
/// - Owns its own private `tv_fog_prep_t` instance and private `MetalFogPipeline`.
/// - Takes ZERO reference to any live `MapFogEngineController` or live `FogVisibilityProducer`.
/// - Never reads, aliases, or mutates the personal live half-res R8 texture cache.
public final class OffscreenFogSnapshotRenderer: @unchecked Sendable {
    public let isolatedRendererId: UUID = UUID()

    private let lock = NSLock()
    private var isolatedPrepHandle: OpaquePointer?
    private let isolatedPipeline: MetalFogPipeline
    private var nextGenerationId: UInt64 = 0

    public init() throws {
        var handle: OpaquePointer?
        let status = tv_fog_prep_create(&handle)
        if let err = MapFogEngineError.from(status) {
            throw err
        }
        guard let validHandle = handle else {
            throw MapFogEngineError.nativeCreationFailed(status.rawValue)
        }
        self.isolatedPrepHandle = validHandle
        self.isolatedPipeline = MetalFogPipeline()
    }

    deinit {
        lock.lock()
        let handle = isolatedPrepHandle
        isolatedPrepHandle = nil
        lock.unlock()
        if let handle {
            tv_fog_prep_destroy(handle)
        }
    }

    /// Deterministically renders a single pre-masked snapshot on the isolated offscreen pipeline.
    public func renderSnapshot(
        maskedCells: [FogCellInput],
        maskedCorridors: [FogCorridorPoint],
        viewport: GeoBoundingBox,
        zoom: Double,
        pitchDeg: Double = 0.0,
        visualConfig: FogVisualConfig = FogVisualConfig(),
        pixelSize: (width: Int, height: Int) = (1080, 1080)
    ) throws -> OffscreenFogSnapshotResult {
        lock.lock()
        defer { lock.unlock() }

        guard let handle = isolatedPrepHandle else {
            throw MapFogEngineError.invalidArgument
        }

        let cCells = maskedCells.map(\.cStruct)
        let cellStatus: tv_fog_status_t = cCells.withUnsafeBufferPointer { buf in
            tv_fog_prep_set_explored_cells(handle, buf.baseAddress, buf.count)
        }
        if let err = MapFogEngineError.from(cellStatus) {
            throw err
        }

        let cPoints = maskedCorridors.map(\.cStruct)
        let corridorStatus: tv_fog_status_t = cPoints.withUnsafeBufferPointer { buf in
            tv_fog_prep_set_corridors(handle, buf.baseAddress, buf.count)
        }
        if let err = MapFogEngineError.from(corridorStatus) {
            throw err
        }

        nextGenerationId += 1
        var vp = tv_fog_viewport_t(
            min_lat: viewport.minLat,
            max_lat: viewport.maxLat,
            min_lon: viewport.minLon,
            max_lon: viewport.maxLon,
            zoom: zoom,
            pitch_deg: Float(min(max(pitchDeg, 0.0), 60.0)),
            pad_ratio: 0.10,
            generation_id: nextGenerationId
        )

        var cGeom = tv_fog_geometry_t()
        let prepStatus = tv_fog_prep_prepare_sync(handle, &vp, &cGeom)
        if let err = MapFogEngineError.from(prepStatus) {
            throw err
        }
        let geometry = FogGeometryBuffer(cGeometry: cGeom)
        tv_fog_prep_release_buffer(handle, &cGeom)

        // Snapshots are always static (shimmer disabled).
        let staticStyle = visualConfig.withRecordingActive(true)
        let mvp = FogProjectionMath.makeViewportOrthographicMVP(
            minLat: viewport.minLat,
            maxLat: viewport.maxLat,
            minLon: viewport.minLon,
            maxLon: viewport.maxLon,
            anchorMercatorX: geometry.anchorMercatorX,
            anchorMercatorY: geometry.anchorMercatorY
        )

        let executed = isolatedPipeline.updatePass1IfNeeded(
            geometry: geometry,
            visualConfig: staticStyle,
            viewportPixels: pixelSize,
            anchoredMvp: mvp,
            forceRedraw: true
        )

        let halfW = max(1, pixelSize.width / 2)
        let halfH = max(1, pixelSize.height / 2)

        return OffscreenFogSnapshotResult(
            isolatedRendererId: isolatedRendererId,
            geometry: geometry,
            maskWidth: halfW,
            maskHeight: halfH,
            effectiveVisualConfig: staticStyle,
            renderedOnMetal: isolatedPipeline.isMetalPipelineCompiled,
            pass1Executed: executed
        )
    }
}
