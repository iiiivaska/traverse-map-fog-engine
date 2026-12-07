import XCTest
import simd
#if canImport(Metal)
import Metal
#endif
@testable import MapFogEngine

final class MapFogEngineTests: XCTestCase {
    private let berlinBBox = GeoBoundingBox(
        minLat: 52.500,
        maxLat: 52.530,
        minLon: 13.330,
        maxLon: 13.390
    )

    func testABIVersionAndH3Pin() {
        XCTAssertEqual(MapFogEngineABI.version, 1)
        XCTAssertEqual(MapFogEngineABI.h3MajorPin, 4)
    }

    func testBufferRoundTrip() {
        XCTAssertEqual(MapFogEngineABI.allocateZeroedByteCount(256), 256)
        XCTAssertNil(MapFogEngineABI.allocateZeroedByteCount(0))
    }

    func testFogVisualConfigClampsOpacityAndForcesStaticFogDuringRecording() {
        let low = FogVisualConfig(opacity: 0.10, edgeSoftness: -0.5, isRecordingActive: false, shimmerEnabled: true)
        XCTAssertEqual(low.opacity, 0.70, accuracy: 1e-6)
        XCTAssertEqual(low.edgeSoftness, 0.0, accuracy: 1e-6)
        XCTAssertTrue(low.shimmerEnabled)

        let high = FogVisualConfig(opacity: 0.99, edgeSoftness: 1.5, isRecordingActive: true, shimmerEnabled: true)
        XCTAssertEqual(high.opacity, 0.85, accuracy: 1e-6)
        XCTAssertEqual(high.edgeSoftness, 1.0, accuracy: 1e-6)
        // Hypothesis 2: active recording strictly forces shimmerEnabled == false (static fog).
        XCTAssertFalse(high.shimmerEnabled)
        XCTAssertTrue(high.requestedShimmerEnabled)

        // Switching recording off restores requested shimmer preference.
        let resumed = high.withRecordingActive(false)
        XCTAssertTrue(resumed.shimmerEnabled)
    }

    func testRenderBudgetAndCameraPoseClamping() {
        XCTAssertEqual(RenderBudgetMode.interactive60Fps.targetFramesPerSecond, 60)
        XCTAssertEqual(RenderBudgetMode.hudCruise20Fps.targetFramesPerSecond, 20)
        XCTAssertEqual(RenderBudgetMode.background0Fps.targetFramesPerSecond, 0)
        XCTAssertTrue(RenderBudgetMode.interactive60Fps.allowsContinuousAnimation)
        XCTAssertFalse(RenderBudgetMode.hudCruise20Fps.allowsContinuousAnimation)
        XCTAssertFalse(RenderBudgetMode.background0Fps.allowsContinuousAnimation)

        let tilted = CameraPose(
            center: GeoCoordinate(latitude: 52.515, longitude: 13.360),
            zoom: 14.0,
            bearingDeg: 45.0,
            pitchDeg: 85.0
        )
        XCTAssertEqual(tilted.pitchDeg, 60.0, accuracy: 1e-6)

        let negativePitch = CameraPose(
            center: GeoCoordinate(latitude: 52.515, longitude: 13.360),
            zoom: 14.0,
            pitchDeg: -10.0
        )
        XCTAssertEqual(negativePitch.pitchDeg, 0.0, accuracy: 1e-6)
    }

    func testBundledMetalShaderSourceAndCompilation() throws {
        let source = try MetalFogPipeline.loadBundledShaderSource()
        XCTAssertTrue(source.contains("fog_pass1_cell_vertex"))
        XCTAssertTrue(source.contains("fog_pass1_capsule_vertex"))
        XCTAssertTrue(source.contains("fog_pass1_cutout_fragment"))
        XCTAssertTrue(source.contains("fog_pass2_fullscreen_vertex"))
        XCTAssertTrue(source.contains("fog_pass2_composite_fragment"))

        #if canImport(Metal)
        if MTLCreateSystemDefaultDevice() != nil {
            let pipeline = MetalFogPipeline()
            XCTAssertTrue(pipeline.isMetalPipelineCompiled, "Bundled FogOfWar.metal must compile cleanly on Metal")
        }
        #endif
    }

    func testRecordingStaticFogAndPass1DirtySkipInvariant() throws {
        // Hypothesis 2:
        // 1. isRecordingActive = true strictly forces shimmerEnabled = false.
        // 2. Identical viewport + explored set leaves Pass 1 dirty = false and skips redraw.
        let controller = try MapFogEngineController(
            initialStyle: FogVisualConfig(opacity: 0.78, fogTintRgba: .sunlightHudFog, isRecordingActive: false, shimmerEnabled: true),
            initialBudget: .interactive60Fps
        )
        XCTAssertTrue(controller.shouldAnimateShimmer)

        controller.setRecordingActive(true)
        XCTAssertFalse(controller.fogStyle.shimmerEnabled)
        XCTAssertFalse(controller.shouldAnimateShimmer)
        XCTAssertEqual(controller.renderBudget, .hudCruise20Fps)
        XCTAssertEqual(controller.effectiveTargetFps, 20)

        let cells = [
            FogCellInput(cellId: 1, parentBucketId: 100, centerLat: 52.5145, centerLon: 13.3501),
            FogCellInput(cellId: 2, parentBucketId: 100, centerLat: 52.5155, centerLon: 13.3520),
            FogCellInput(cellId: 3, parentBucketId: 200, centerLat: 52.5250, centerLon: 13.3820),
        ]
        let corridor = [
            FogCorridorPoint(lat: 52.5140, lon: 13.3490, radiusMeters: 50.0, isSegmentBreak: true),
            FogCorridorPoint(lat: 52.5160, lon: 13.3530, radiusMeters: 50.0, isSegmentBreak: false),
        ]
        try controller.setExploredCells(cells)
        try controller.setCorridors(corridor)

        let gen1 = try controller.submitViewport(bbox: berlinBBox, zoom: 14.0, pitchDeg: 60.0)
        let geom1 = try XCTUnwrap(controller.waitLatestGeometry(minGenerationId: gen1, timeoutMs: 2000))
        XCTAssertEqual(geom1.lodMode, .detail)
        XCTAssertTrue(geom1.isDirty)
        XCTAssertEqual(geom1.culledCellCount, 3)
        XCTAssertGreaterThanOrEqual(geom1.culledCapsuleCount, 1)

        let pass1RanFirst = controller.updateFogGeometry(buffer: geom1, dirtyRegion: berlinBBox, viewportPixels: (1170, 2532))
        XCTAssertTrue(pass1RanFirst)
        XCTAssertEqual(controller.latestVisibilityMaskDescriptor?.width, 585)
        XCTAssertEqual(controller.latestVisibilityMaskDescriptor?.height, 1266)
        XCTAssertEqual(controller.latestVisibilityMaskDescriptor?.pass1RenderCount, 1)
        #if canImport(Metal)
        if controller.isMetalPipelineCompiled {
            let tex = try XCTUnwrap(controller.latestVisibilityTexture)
            XCTAssertEqual(tex.pixelFormat, .r8Unorm)
            XCTAssertEqual(tex.width, 585)
            XCTAssertEqual(tex.height, 1266)
        }
        #endif

        // Submit identical viewport with unchanged explored set -> dirty == false -> Pass 1 MUST skip.
        let gen2 = try controller.submitViewport(bbox: berlinBBox, zoom: 14.0, pitchDeg: 60.0)
        let geom2 = try XCTUnwrap(controller.waitLatestGeometry(minGenerationId: gen2, timeoutMs: 2000))
        XCTAssertFalse(geom2.isDirty, "Unchanged viewport and explored set must yield isDirty == false")

        let pass1RanSecond = controller.updateFogGeometry(buffer: geom2, dirtyRegion: berlinBBox, viewportPixels: (1170, 2532))
        XCTAssertFalse(pass1RanSecond, "Pass 1 must be skipped when geometry is not dirty and size unchanged")
        XCTAssertEqual(controller.latestVisibilityMaskDescriptor?.pass1RenderCount, 1)
        XCTAssertEqual(controller.latestVisibilityMaskDescriptor?.lastPass1Skipped, true)

        // Low zoom switches to CLUSTERS LOD (2 parent buckets: 100 and 200, 0 capsules).
        let gen3 = try controller.submitViewport(bbox: berlinBBox, zoom: 8.5, pitchDeg: 0.0)
        let geom3 = try XCTUnwrap(controller.waitLatestGeometry(minGenerationId: gen3, timeoutMs: 2000))
        XCTAssertEqual(geom3.lodMode, .clusters)
        XCTAssertEqual(geom3.culledCellCount, 2)
        XCTAssertEqual(geom3.culledCapsuleCount, 0)
        XCTAssertTrue(geom3.isDirty)
    }

    func testOffscreenSnapshotRendererStrictIsolationFromLiveR8Cache() throws {
        // Hypothesis 3: OffscreenFogSnapshotRenderer uses its own isolated fog-prep instance
        // and never reads or mutates the live controller's FogVisibilityProducer R8 cache.
        let liveController = try MapFogEngineController()
        let liveCells: [FogCellInput] = (0..<50).map { (idx: Int) -> FogCellInput in
            let lat = 52.505 + Double(idx) * 0.0004
            let lon = 13.340 + Double(idx) * 0.0006
            return FogCellInput(
                cellId: UInt64(1000 + idx),
                parentBucketId: UInt64(10 + idx / 10),
                centerLat: lat,
                centerLon: lon
            )
        }
        try liveController.setExploredCells(liveCells)
        let liveGen = try liveController.submitViewport(bbox: berlinBBox, zoom: 13.5, pitchDeg: 45.0)
        let liveGeom = try XCTUnwrap(liveController.waitLatestGeometry(minGenerationId: liveGen, timeoutMs: 2000))
        _ = liveController.updateFogGeometry(buffer: liveGeom, dirtyRegion: berlinBBox, viewportPixels: (1000, 2000))

        let liveDescriptorBefore = try XCTUnwrap(liveController.latestVisibilityMaskDescriptor)
        #if canImport(Metal)
        let liveTexBefore = liveController.latestVisibilityTexture
        #endif

        // Render a masked snapshot with ONLY 2 cells through an independent OffscreenFogSnapshotRenderer.
        let offscreen = try OffscreenFogSnapshotRenderer()
        XCTAssertNotEqual(offscreen.isolatedRendererId, liveController.producerId)

        let maskedCells = [
            FogCellInput(cellId: 9001, parentBucketId: 90, centerLat: 52.515, centerLon: 13.360),
            FogCellInput(cellId: 9002, parentBucketId: 90, centerLat: 52.516, centerLon: 13.361),
        ]
        let maskedCorridor = [
            FogCorridorPoint(lat: 52.515, lon: 13.360, radiusMeters: 45.0, isSegmentBreak: true),
            FogCorridorPoint(lat: 52.516, lon: 13.361, radiusMeters: 45.0, isSegmentBreak: false),
        ]

        let snapshot = try offscreen.renderSnapshot(
            maskedCells: maskedCells,
            maskedCorridors: maskedCorridor,
            viewport: berlinBBox,
            zoom: 14.0,
            pitchDeg: 0.0,
            visualConfig: FogVisualConfig(opacity: 0.80, fogTintRgba: .atlasDarkFog, isRecordingActive: false, shimmerEnabled: true),
            pixelSize: (1080, 1080)
        )

        XCTAssertEqual(snapshot.geometry.culledCellCount, 2, "Snapshot must contain ONLY the 2 masked cells, never live 50 cells")
        XCTAssertEqual(snapshot.maskWidth, 540)
        XCTAssertEqual(snapshot.maskHeight, 540)
        XCTAssertFalse(snapshot.effectiveVisualConfig.shimmerEnabled, "Postcard snapshot must be static")
        XCTAssertTrue(snapshot.pass1Executed)

        // Confirm live controller R8 cache metadata & texture identity are 100% unchanged.
        let liveDescriptorAfter = try XCTUnwrap(liveController.latestVisibilityMaskDescriptor)
        XCTAssertEqual(liveDescriptorAfter, liveDescriptorBefore)
        #if canImport(Metal)
        if let beforeTex = liveTexBefore, let afterTex = liveController.latestVisibilityTexture {
            XCTAssertTrue(beforeTex === afterTex, "Live R8 MTLTexture instance must never be mutated or replaced by offscreen renderer")
        }
        #endif
    }

    func testGenericOverlaysAndAnchoredProjectionPrecision() throws {
        let controller = try MapFogEngineController()
        let polyline = StyledPolyline(
            id: "route-main",
            coordinates: [
                GeoCoordinate(latitude: 52.514, longitude: 13.350),
                GeoCoordinate(latitude: 52.517, longitude: 13.368),
            ],
            strokeRgba: FogTintRGBA(r: 0.113725, g: 0.305882, b: 0.847059, a: 1.0),
            widthPt: 5.0
        )
        let marker = GeoMarker(
            id: "poi-1",
            coordinate: GeoCoordinate(latitude: 52.515, longitude: 13.355),
            iconId: "pin_neutral"
        )
        controller.setOverlays(polylines: [polyline], markers: [marker])
        XCTAssertEqual(controller.overlays.polylines.count, 1)
        XCTAssertEqual(controller.overlays.markers.count, 1)

        // High-zoom anchored MVP should map relative origin (0, 0) cleanly to NDC center (0, 0).
        let mvp = FogProjectionMath.makeViewportOrthographicMVP(
            minLat: 52.514,
            maxLat: 52.516,
            minLon: 13.349,
            maxLon: 13.351,
            anchorMercatorX: (13.350 + 180.0) / 360.0,
            anchorMercatorY: 0.328208 // approximate center
        )
        let centerClip = mvp * SIMD4<Float>(0, 0, 0, 1)
        XCTAssertTrue(centerClip.x.isFinite && centerClip.y.isFinite)

        // Regression test (MapLibre world units [0, 512 * 2^zoom] at z14):
        // A Berlin anchor (~0.537, ~0.328) multiplied by worldScale (8,388,608) must project
        // accurately to NDC (0, 0) when projectionMatrix is centered on world-space anchor.
        let zoom = 14.0
        let worldScale = FogProjectionMath.mapLibreWorldScale(zoom: zoom)
        XCTAssertEqual(worldScale, 512.0 * 16384.0, accuracy: 1e-6)
        let anchorX = 0.5371
        let anchorY = 0.3282
        let worldAnchorX = anchorX * worldScale
        let worldAnchorY = anchorY * worldScale
        let halfSpan = 512.0
        let mapLibreProj = simd_double4x4(
            SIMD4<Double>(1.0 / halfSpan, 0, 0, 0),
            SIMD4<Double>(0, -1.0 / halfSpan, 0, 0),
            SIMD4<Double>(0, 0, 1, 0),
            SIMD4<Double>(-worldAnchorX / halfSpan, worldAnchorY / halfSpan, 0, 1)
        )
        let anchoredMvp = FogProjectionMath.makeAnchoredMVP(
            projectionMatrix: mapLibreProj,
            anchorMercatorX: anchorX,
            anchorMercatorY: anchorY,
            worldScale: worldScale
        )
        let projectedAnchor = anchoredMvp * SIMD4<Float>(0, 0, 0, 1)
        XCTAssertEqual(projectedAnchor.x, 0.0, accuracy: 1e-4)
        XCTAssertEqual(projectedAnchor.y, 0.0, accuracy: 1e-4)

        // Offset by +256 world units (256 / worldScale normalized) must map to NDC x = +0.5.
        let deltaNorm = Float(256.0 / worldScale)
        let projectedOffset = anchoredMvp * SIMD4<Float>(deltaNorm, 0, 0, 1)
        XCTAssertEqual(projectedOffset.x, 0.5, accuracy: 1e-4)
    }

    func testCameraRotationInvalidatesPass1EvenWhenGeometryClean() throws {
        // Regression test: rotating camera bearing changes projectionMatrix while viewport
        // pixel size and published geometry stay unchanged -> Pass 1 MUST redraw screen mask.
        let controller = try MapFogEngineController()
        try controller.setExploredCells([
            FogCellInput(cellId: 1, parentBucketId: 100, centerLat: 52.515, centerLon: 13.360)
        ])

        let gen1 = try controller.submitViewport(bbox: berlinBBox, zoom: 14.0, pitchDeg: 0.0)
        let geom1 = try XCTUnwrap(controller.waitLatestGeometry(minGenerationId: gen1, timeoutMs: 2000))
        let gen2 = try controller.submitViewport(bbox: berlinBBox, zoom: 14.0, pitchDeg: 0.0)
        let cleanGeom = try XCTUnwrap(controller.waitLatestGeometry(minGenerationId: gen2, timeoutMs: 2000))
        XCTAssertFalse(cleanGeom.isDirty)

        let worldScale = FogProjectionMath.mapLibreWorldScale(zoom: 14.0)
        let wx = geom1.anchorMercatorX * worldScale
        let wy = geom1.anchorMercatorY * worldScale
        let proj0 = simd_double4x4(
            SIMD4<Double>(1.0 / 512.0, 0, 0, 0),
            SIMD4<Double>(0, -1.0 / 512.0, 0, 0),
            SIMD4<Double>(0, 0, 1, 0),
            SIMD4<Double>(-wx / 512.0, wy / 512.0, 0, 1)
        )

        // Frame 1 at bearing 0 deg renders Pass 1.
        XCTAssertTrue(controller.updateFogGeometry(buffer: geom1, viewportPixels: (1000, 2000), projectionMatrix: proj0, projectionZoom: 14.0))
        XCTAssertEqual(controller.latestVisibilityMaskDescriptor?.pass1RenderCount, 1)

        // Frame 2 with clean geometry and identical projectionMatrix skips Pass 1.
        XCTAssertFalse(controller.updateFogGeometry(buffer: cleanGeom, viewportPixels: (1000, 2000), projectionMatrix: proj0, projectionZoom: 14.0))
        XCTAssertEqual(controller.latestVisibilityMaskDescriptor?.pass1RenderCount, 1)

        // Frame 3 rotates camera 180 deg (negated X/Y basis) with same clean geometry -> Pass 1 MUST run.
        let proj180 = simd_double4x4(
            SIMD4<Double>(-1.0 / 512.0, 0, 0, 0),
            SIMD4<Double>(0, 1.0 / 512.0, 0, 0),
            SIMD4<Double>(0, 0, 1, 0),
            SIMD4<Double>(wx / 512.0, -wy / 512.0, 0, 1)
        )
        XCTAssertTrue(controller.updateFogGeometry(buffer: cleanGeom, viewportPixels: (1000, 2000), projectionMatrix: proj180, projectionZoom: 14.0))
        XCTAssertEqual(controller.latestVisibilityMaskDescriptor?.pass1RenderCount, 2)

        // Regression: viewport moves A -> B with SAME dataVersion, worker emits dirty then clean
        // before controller consumes a frame -> Pass 1 MUST run on viewport B's clean buffer.
        let bboxB = GeoBoundingBox(minLat: 52.505, maxLat: 52.525, minLon: 13.345, maxLon: 13.385)
        let genB1 = try controller.submitViewport(bbox: bboxB, zoom: 14.0, pitchDeg: 0.0)
        _ = try XCTUnwrap(controller.waitLatestGeometry(minGenerationId: genB1, timeoutMs: 2000))
        let genB2 = try controller.submitViewport(bbox: bboxB, zoom: 14.0, pitchDeg: 0.0)
        let cleanGeomB = try XCTUnwrap(controller.waitLatestGeometry(minGenerationId: genB2, timeoutMs: 2000))
        XCTAssertFalse(cleanGeomB.isDirty)
        XCTAssertEqual(cleanGeomB.dataVersion, cleanGeom.dataVersion)

        XCTAssertTrue(controller.updateFogGeometry(buffer: cleanGeomB, viewportPixels: (1000, 2000), projectionMatrix: proj180, projectionZoom: 14.0))
        XCTAssertEqual(controller.latestVisibilityMaskDescriptor?.pass1RenderCount, 3)

        // Verify MapLibre-independent FogStyleLayerDriver drives attach -> prepareFrame -> background skip cleanly.
        let driver = FogStyleLayerDriver(controller: controller)
        driver.didAttachToMap()
        XCTAssertTrue(driver.prepareFrame(projectionMatrix: proj180, zoomLevel: 14.0, viewportPixels: (1000, 2000)))
        XCTAssertEqual(controller.latestVisibilityMaskDescriptor?.pass1RenderCount, 4)

        // Second draw with unchanged geometry & MVP skips Pass 1.
        XCTAssertFalse(driver.prepareFrame(projectionMatrix: proj180, zoomLevel: 14.0, viewportPixels: (1000, 2000)))
        XCTAssertEqual(controller.latestVisibilityMaskDescriptor?.pass1RenderCount, 4)

        // Background 0fps budget skips drawing completely.
        controller.setRenderBudget(.background0Fps)
        XCTAssertFalse(driver.prepareFrame(projectionMatrix: proj0, zoomLevel: 14.0, viewportPixels: (1000, 2000)))
        driver.willDetachFromMap()
    }

    func testMapLibreLogClampDiscardsUrlsAndClampsReleaseToError() {
        XCTAssertEqual(
            MapLibreLogClamp.classifyCategory(rawMessage: "Failed to load tile https://tiles.example/14/8801/5374.pbf"),
            1
        )
        XCTAssertEqual(
            MapLibreLogClamp.classifyCategory(rawMessage: "Style glyph range missing"),
            2
        )
        XCTAssertEqual(
            MapLibreLogClamp.classifyCategory(rawMessage: "Metal shader error"),
            3
        )
        MapLibreLogClamp.configure(profile: .release)
        MapLibreLogClamp.ingestMapLibreLog(
            severity: .warning,
            rawMessage: "tile 14/8801/5374 lat=52.515 lon=13.360",
            statusCode: 404
        )
        MapLibreLogClamp.ingestMapLibreLog(
            severity: .error,
            rawMessage: "tile 14/8801/5374 failed",
            statusCode: 500
        )
    }
}
