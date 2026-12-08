import Foundation
import simd
#if canImport(Metal)
import Metal
#endif

// INVARIANT: Kept decoupled from MapLibre binary SDK so macOS host `swift test` runs without iOS-only XCFramework.
public final class FogStyleLayerDriver {
    private weak var controller: MapFogEngineController?
    private var shimmerStartTimestamp: CFAbsoluteTime = CFAbsoluteTimeGetCurrent()

    public init(controller: MapFogEngineController) {
        self.controller = controller
    }

    public func didAttachToMap() {
        shimmerStartTimestamp = CFAbsoluteTimeGetCurrent()
        controller?.invalidateVisibilityMask()
    }

    public func willDetachFromMap() {
        controller?.invalidateVisibilityMask()
    }

    @discardableResult
    public func prepareFrame(
        projectionMatrix: simd_double4x4,
        zoomLevel: Double,
        viewportPixels: (width: Int, height: Int)
    ) -> Bool {
        guard let controller, controller.renderBudget != .background0Fps else {
            return false
        }
        guard let latest = controller.acquireLatestGeometry() else {
            return false
        }
        return controller.updateFogGeometry(
            buffer: latest,
            viewportPixels: viewportPixels,
            projectionMatrix: projectionMatrix,
            projectionZoom: zoomLevel
        )
    }

    #if canImport(Metal)
    public func drawMetalFrame(
        projectionMatrix: simd_double4x4,
        zoomLevel: Double,
        viewportPixels: (width: Int, height: Int),
        renderEncoder: MTLRenderCommandEncoder?
    ) {
        guard let controller, controller.renderBudget != .background0Fps else {
            return
        }
        _ = prepareFrame(
            projectionMatrix: projectionMatrix,
            zoomLevel: zoomLevel,
            viewportPixels: viewportPixels
        )
        if let encoder = renderEncoder {
            let elapsed = Float(CFAbsoluteTimeGetCurrent() - shimmerStartTimestamp)
            controller.metalPipeline.encodePass2(
                encoder: encoder,
                visualConfig: controller.fogStyle,
                renderBudget: controller.renderBudget,
                shimmerTimeSeconds: elapsed
            )
        }
    }
    #endif
}

#if canImport(MapLibre) && canImport(Metal)
import MapLibre

public final class FogOfWarStyleLayer: MLNCustomStyleLayer {
    private let driver: FogStyleLayerDriver

    public init(identifier: String, controller: MapFogEngineController) {
        self.driver = FogStyleLayerDriver(controller: controller)
        super.init(identifier: identifier)
    }

    public override func didMove(to mapView: MLNMapView) {
        super.didMove(to: mapView)
        driver.didAttachToMap()
    }

    public override func willMove(from mapView: MLNMapView) {
        driver.willDetachFromMap()
        super.willMove(from: mapView)
    }

    public override func draw(in mapView: MLNMapView, with context: MLNStyleLayerDrawingContext) {
        let vpWidth = max(1, Int(context.size.width * mapView.contentScaleFactor))
        let vpHeight = max(1, Int(context.size.height * mapView.contentScaleFactor))
        driver.drawMetalFrame(
            projectionMatrix: convertProjectionMatrix(context.projectionMatrix),
            zoomLevel: context.zoomLevel,
            viewportPixels: (vpWidth, vpHeight),
            renderEncoder: self.renderEncoder
        )
    }

    private func convertProjectionMatrix(_ m: MLNMatrix4) -> simd_double4x4 {
        simd_double4x4(
            SIMD4<Double>(m.m00, m.m01, m.m02, m.m03),
            SIMD4<Double>(m.m10, m.m11, m.m12, m.m13),
            SIMD4<Double>(m.m20, m.m21, m.m22, m.m23),
            SIMD4<Double>(m.m30, m.m31, m.m32, m.m33)
        )
    }
}
#endif
