import CFogPrep
import Foundation
import simd
#if canImport(Metal)
import Metal
#endif

/// Primary iOS/macOS controller for `packages/map-fog-engine` (ADR-001 §6.2 & ADR-002 §2.2).
/// Owns an isolated worker-thread `fog-prep` handle, live half-res R8 Metal pipeline,
/// adaptive FPS budget, static-fog recording policy, and generic polyline/marker overlays.
public final class MapFogEngineController: FogVisibilityProducer, @unchecked Sendable {
    public let producerId: UUID = UUID()

    private let lock = NSLock()
    private var prepHandle: OpaquePointer?
    private let pipeline: MetalFogPipeline

    private var nextGenerationId: UInt64 = 0
    private var fogStyleValue: FogVisualConfig
    private var renderBudgetValue: RenderBudgetMode
    private var cameraPoseValue: CameraPose
    private var polylinesValue: [StyledPolyline] = []
    private var markersValue: [GeoMarker] = []
    private var lastViewportBBox: GeoBoundingBox = GeoBoundingBox(
        minLat: 52.500, maxLat: 52.530, minLon: 13.330, maxLon: 13.390
    )

    public init(
        initialStyle: FogVisualConfig = FogVisualConfig(),
        initialBudget: RenderBudgetMode = .interactive60Fps,
        initialCamera: CameraPose = CameraPose(
            center: GeoCoordinate(latitude: 52.515, longitude: 13.360),
            zoom: 13.0,
            pitchDeg: 0.0
        )
    ) throws {
        var handle: OpaquePointer?
        let status = tv_fog_prep_create(&handle)
        if let err = MapFogEngineError.from(status) {
            throw err
        }
        guard let validHandle = handle else {
            throw MapFogEngineError.nativeCreationFailed(status.rawValue)
        }
        self.prepHandle = validHandle
        self.pipeline = MetalFogPipeline()
        self.fogStyleValue = initialStyle
        self.renderBudgetValue = initialBudget
        self.cameraPoseValue = initialCamera
    }

    deinit {
        lock.lock()
        let handle = prepHandle
        prepHandle = nil
        lock.unlock()
        if let handle {
            tv_fog_prep_destroy(handle)
        }
    }

    // MARK: - FogVisibilityProducer (v1.1 terrain interface)

    public var latestVisibilityMaskDescriptor: FogVisibilityMaskDescriptor? {
        lock.lock()
        defer { lock.unlock() }
        return pipeline.latestDescriptor
    }

    #if canImport(Metal)
    public var latestVisibilityTexture: MTLTexture? {
        lock.lock()
        defer { lock.unlock() }
        return pipeline.r8Texture
    }

    internal var metalPipeline: MetalFogPipeline {
        pipeline
    }
    #endif

    // MARK: - Current State Accessors

    public var fogStyle: FogVisualConfig {
        lock.lock()
        defer { lock.unlock() }
        return fogStyleValue
    }

    public var renderBudget: RenderBudgetMode {
        lock.lock()
        defer { lock.unlock() }
        return renderBudgetValue
    }

    public var cameraPose: CameraPose {
        lock.lock()
        defer { lock.unlock() }
        return cameraPoseValue
    }

    public var overlays: (polylines: [StyledPolyline], markers: [GeoMarker]) {
        lock.lock()
        defer { lock.unlock() }
        return (polylinesValue, markersValue)
    }

    /// True only when shimmer is requested, recording is NOT active, and budget is interactive 60fps.
    public var shouldAnimateShimmer: Bool {
        lock.lock()
        defer { lock.unlock() }
        return fogStyleValue.shimmerEnabled && renderBudgetValue.allowsContinuousAnimation
    }

    /// Effective frame-rate cap obeying `RenderBudgetMode` (`60` / `20` / `0`).
    public var effectiveTargetFps: Int {
        lock.lock()
        defer { lock.unlock() }
        return renderBudgetValue.targetFramesPerSecond
    }

    public var isMetalPipelineCompiled: Bool {
        pipeline.isMetalPipelineCompiled
    }

    // MARK: - Dataset & Worker-Thread Viewport Preparation

    public func setExploredCells(_ cells: [FogCellInput]) throws {
        let cCells = cells.map(\.cStruct)
        lock.lock()
        guard let handle = prepHandle else {
            lock.unlock()
            throw MapFogEngineError.invalidArgument
        }
        let status: tv_fog_status_t = cCells.withUnsafeBufferPointer { buf in
            tv_fog_prep_set_explored_cells(handle, buf.baseAddress, buf.count)
        }
        lock.unlock()
        if let err = MapFogEngineError.from(status) {
            throw err
        }
    }

    public func setCorridors(_ points: [FogCorridorPoint]) throws {
        let cPoints = points.map(\.cStruct)
        lock.lock()
        guard let handle = prepHandle else {
            lock.unlock()
            throw MapFogEngineError.invalidArgument
        }
        let status: tv_fog_status_t = cPoints.withUnsafeBufferPointer { buf in
            tv_fog_prep_set_corridors(handle, buf.baseAddress, buf.count)
        }
        lock.unlock()
        if let err = MapFogEngineError.from(status) {
            throw err
        }
    }

    @discardableResult
    public func submitViewport(
        bbox: GeoBoundingBox,
        zoom: Double,
        pitchDeg: Double = 0.0,
        padRatio: Double = 0.15
    ) throws -> UInt64 {
        lock.lock()
        guard let handle = prepHandle else {
            lock.unlock()
            throw MapFogEngineError.invalidArgument
        }
        nextGenerationId += 1
        let gen = nextGenerationId
        lastViewportBBox = bbox
        var vp = tv_fog_viewport_t(
            min_lat: bbox.minLat,
            max_lat: bbox.maxLat,
            min_lon: bbox.minLon,
            max_lon: bbox.maxLon,
            zoom: zoom,
            pitch_deg: Float(min(max(pitchDeg, 0.0), 60.0)),
            pad_ratio: Float(min(max(padRatio, 0.0), 1.0)),
            generation_id: gen
        )
        let status = tv_fog_prep_submit_viewport(handle, &vp)
        lock.unlock()

        if let err = MapFogEngineError.from(status) {
            throw err
        }
        return gen
    }

    public func acquireLatestGeometry() -> FogGeometryBuffer? {
        lock.lock()
        guard let handle = prepHandle else {
            lock.unlock()
            return nil
        }
        var cGeom = tv_fog_geometry_t()
        let status = tv_fog_prep_acquire_latest(handle, &cGeom)
        guard status == TV_FOG_OK else {
            lock.unlock()
            return nil
        }
        let buffer = FogGeometryBuffer(cGeometry: cGeom)
        tv_fog_prep_release_buffer(handle, &cGeom)
        lock.unlock()
        return buffer
    }

    public func waitLatestGeometry(
        minGenerationId: UInt64,
        timeoutMs: UInt32 = 2000
    ) -> FogGeometryBuffer? {
        // Hold a local pointer copy without holding `lock` across blocking wait.
        lock.lock()
        guard let handle = prepHandle else {
            lock.unlock()
            return nil
        }
        lock.unlock()

        var cGeom = tv_fog_geometry_t()
        let status = tv_fog_prep_wait_latest(handle, minGenerationId, timeoutMs, &cGeom)
        guard status == TV_FOG_OK else {
            return nil
        }
        let buffer = FogGeometryBuffer(cGeometry: cGeom)
        tv_fog_prep_release_buffer(handle, &cGeom)
        return buffer
    }

    // MARK: - ADR-001 §6.2 Public Map & Fog Contract

    /// Uploads CPU-culled corridor capsules & H3 cells into the half-res R8 visibility texture
    /// strictly on dirty-flag (Pass 1 skipped when `buffer.isDirty == false` and size unchanged).
    /// Returns `true` if Pass 1 executed, `false` if skipped.
    @discardableResult
    public func updateFogGeometry(
        buffer: FogGeometryBuffer,
        dirtyRegion: GeoBoundingBox? = nil,
        viewportPixels: (width: Int, height: Int) = (1170, 2532),
        projectionMatrix: simd_double4x4? = nil,
        projectionZoom: Double? = nil
    ) -> Bool {
        lock.lock()
        defer { lock.unlock() }

        let bbox = dirtyRegion ?? lastViewportBBox
        let anchoredMvp: simd_float4x4
        if let projectionMatrix {
            let worldScale = FogProjectionMath.mapLibreWorldScale(zoom: projectionZoom ?? buffer.zoom)
            anchoredMvp = FogProjectionMath.makeAnchoredMVP(
                projectionMatrix: projectionMatrix,
                anchorMercatorX: buffer.anchorMercatorX,
                anchorMercatorY: buffer.anchorMercatorY,
                worldScale: worldScale
            )
        } else {
            anchoredMvp = FogProjectionMath.makeViewportOrthographicMVP(
                minLat: bbox.minLat,
                maxLat: bbox.maxLat,
                minLon: bbox.minLon,
                maxLon: bbox.maxLon,
                anchorMercatorX: buffer.anchorMercatorX,
                anchorMercatorY: buffer.anchorMercatorY
            )
        }

        return pipeline.updatePass1IfNeeded(
            geometry: buffer,
            visualConfig: fogStyleValue,
            viewportPixels: viewportPixels,
            anchoredMvp: anchoredMvp
        )
    }

    public func setFogStyle(_ style: FogVisualConfig) {
        lock.lock()
        fogStyleValue = style
        lock.unlock()
    }

    /// Toggles active recording mode: forces static fog (`shimmerEnabled = false`) and caps active
    /// foreground rendering to `hudCruise20Fps` unless already backgrounded (`background0Fps`).
    public func setRecordingActive(_ active: Bool) {
        lock.lock()
        fogStyleValue = fogStyleValue.withRecordingActive(active)
        if active && renderBudgetValue == .interactive60Fps {
            renderBudgetValue = .hudCruise20Fps
        }
        lock.unlock()
    }

    public func setRenderBudget(_ mode: RenderBudgetMode) {
        lock.lock()
        renderBudgetValue = mode
        lock.unlock()
    }

    public func setOverlays(polylines: [StyledPolyline], markers: [GeoMarker]) {
        lock.lock()
        polylinesValue = polylines
        markersValue = markers
        lock.unlock()
    }

    public func setCamera(_ pose: CameraPose, animated: Bool = true) {
        _ = animated
        lock.lock()
        cameraPoseValue = pose
        lock.unlock()
    }

    public func invalidateVisibilityMask() {
        lock.lock()
        pipeline.invalidateMask()
        lock.unlock()
    }
}
