import Foundation
import simd
#if canImport(Metal)
import Metal
#endif

/// Pass 1 uniforms matching `FogPass1Uniforms` in `Shaders/FogOfWar.metal`.
internal struct FogPass1UniformsPayload {
    var anchoredMvp: simd_float4x4
    var edgeSoftness: Float
    var padding0: Float = 0
    var padding1: Float = 0
    var padding2: Float = 0
}

/// Pass 2 uniforms matching `FogPass2Uniforms` in `Shaders/FogOfWar.metal`.
internal struct FogPass2UniformsPayload {
    var fogTintRgba: SIMD4<Float>
    var opacity: Float
    var shimmerTime: Float
    var shimmerAmplitude: Float
    var padding: Float = 0
}

/// Utility computing double-precision camera-anchor-relative MVP to prevent z14-z18 float32 jitter.
public enum FogProjectionMath {
    /// MapLibre Native Mercator world size in tile-world units for a given zoom level (`512 * 2^zoom`).
    public static func mapLibreWorldScale(zoom: Double) -> Double {
        512.0 * pow(2.0, zoom)
    }

    /// Pre-multiplies a 4x4 column-major double projection matrix by
    /// `Translate(worldScale * anchorX, worldScale * anchorY, 0) * Scale(worldScale, worldScale, 1)`
    /// in double precision before narrowing to `simd_float4x4`.
    ///
    /// Pass `worldScale = mapLibreWorldScale(zoom: context.zoomLevel)` for MapLibre Native
    /// `projectionMatrix` (`[0, 512 * 2^zoom]`), or `1.0` for normalized `[0, 1]` orthographic matrices.
    public static func makeAnchoredMVP(
        projectionMatrix: simd_double4x4,
        anchorMercatorX: Double,
        anchorMercatorY: Double,
        worldScale: Double = 1.0
    ) -> simd_float4x4 {
        var normToWorld = matrix_identity_double4x4
        normToWorld.columns.0 = SIMD4<Double>(worldScale, 0.0, 0.0, 0.0)
        normToWorld.columns.1 = SIMD4<Double>(0.0, worldScale, 0.0, 0.0)
        normToWorld.columns.3 = SIMD4<Double>(
            worldScale * anchorMercatorX,
            worldScale * anchorMercatorY,
            0.0,
            1.0
        )
        let anchored = simd_mul(projectionMatrix, normToWorld)
        return simd_float4x4(
            SIMD4<Float>(anchored.columns.0),
            SIMD4<Float>(anchored.columns.1),
            SIMD4<Float>(anchored.columns.2),
            SIMD4<Float>(anchored.columns.3)
        )
    }

    /// Compares two 4x4 float matrices with tolerance to detect camera pan/zoom/bearing/pitch changes.
    public static func matricesDiffer(_ a: simd_float4x4, _ b: simd_float4x4, epsilon: Float = 1e-6) -> Bool {
        let colsA = [a.columns.0, a.columns.1, a.columns.2, a.columns.3]
        let colsB = [b.columns.0, b.columns.1, b.columns.2, b.columns.3]
        for i in 0..<4 {
            let diff = simd_abs(colsA[i] - colsB[i])
            if diff.x > epsilon || diff.y > epsilon || diff.z > epsilon || diff.w > epsilon {
                return true
            }
        }
        return false
    }

    /// Builds a simple orthographic projection mapping a Mercator viewport box into clip space `[-1, 1]^2`
    /// for headless offscreen snapshots and unit tests.
    public static func makeViewportOrthographicMVP(
        minLat: Double,
        maxLat: Double,
        minLon: Double,
        maxLon: Double,
        anchorMercatorX: Double,
        anchorMercatorY: Double
    ) -> simd_float4x4 {
        let minX = (minLon + 180.0) / 360.0
        let maxX = (maxLon + 180.0) / 360.0
        let yNorth = mercatorY(maxLat)
        let ySouth = mercatorY(minLat)
        let minY = min(yNorth, ySouth)
        let maxY = max(yNorth, ySouth)

        let halfW = max(1e-7, 0.5 * (maxX - minX))
        let halfH = max(1e-7, 0.5 * (maxY - minY))
        let centerX = 0.5 * (minX + maxX)
        let centerY = 0.5 * (minY + maxY)

        // Maps world point `(x, y)` to NDC: `((x - centerX) / halfW, (centerY - y) / halfH)`
        let sx = 1.0 / halfW
        let sy = -1.0 / halfH
        let tx = -centerX * sx
        let ty = -centerY * sy

        let proj = simd_double4x4(
            SIMD4<Double>(sx, 0, 0, 0),
            SIMD4<Double>(0, sy, 0, 0),
            SIMD4<Double>(0, 0, 1, 0),
            SIMD4<Double>(tx, ty, 0, 1)
        )
        return makeAnchoredMVP(
            projectionMatrix: proj,
            anchorMercatorX: anchorMercatorX,
            anchorMercatorY: anchorMercatorY
        )
    }

    private static func mercatorY(_ latDeg: Double) -> Double {
        let clamped = min(max(latDeg, -85.05112878), 85.05112878)
        let rad = clamped * (.pi / 180.0)
        let sinLat = sin(rad)
        return 0.5 - log((1.0 + sinLat) / (1.0 - sinLat)) / (4.0 * .pi)
    }
}

/// Manages the 2-pass Metal `Fog of War` shader pipeline (half-res `r8Unorm` cutout + fullscreen blend).
/// Gracefully supports headless CI hosts without an active Metal GPU while executing real Metal
/// compilation and Pass 1 rendering whenever `MTLCreateSystemDefaultDevice()` is available.
public final class MetalFogPipeline {
    public static func loadBundledShaderSource() throws -> String {
        guard let url = Bundle.module.url(forResource: "FogOfWar", withExtension: "metal") else {
            throw MapFogEngineError.shaderResourceMissing
        }
        return try String(contentsOf: url, encoding: .utf8)
    }

    private struct RenderedGeometrySignature: Equatable {
        let anchorMercatorX: Double
        let anchorMercatorY: Double
        let zoom: Double
        let lodMode: FogLodMode
        let culledCellCount: Int
        let culledCapsuleCount: Int
        let dataVersion: UInt64

        init(_ g: FogGeometryBuffer) {
            self.anchorMercatorX = g.anchorMercatorX
            self.anchorMercatorY = g.anchorMercatorY
            self.zoom = g.zoom
            self.lodMode = g.lodMode
            self.culledCellCount = g.culledCellCount
            self.culledCapsuleCount = g.culledCapsuleCount
            self.dataVersion = g.dataVersion
        }
    }

    private var lastMaskWidth: Int = 0
    private var lastMaskHeight: Int = 0
    private var lastRenderedGeneration: UInt64 = 0
    private var lastRenderedSignature: RenderedGeometrySignature?
    private var lastRenderedAnchoredMvp: simd_float4x4?
    private var hasRenderedOnce: Bool = false

    public private(set) var pass1RenderCount: UInt64 = 0
    public private(set) var lastPass1Skipped: Bool = false
    public private(set) var latestDescriptor: FogVisibilityMaskDescriptor?

    #if canImport(Metal)
    private let device: MTLDevice?
    private let commandQueue: MTLCommandQueue?
    private var pass1CellPipeline: MTLRenderPipelineState?
    private var pass1CapsulePipeline: MTLRenderPipelineState?
    private var pass2CompositePipeline: MTLRenderPipelineState?
    private var linearSampler: MTLSamplerState?
    public private(set) var r8Texture: MTLTexture?
    public private(set) var isMetalPipelineCompiled: Bool = false

    public init(device: MTLDevice? = MTLCreateSystemDefaultDevice()) {
        self.device = device
        self.commandQueue = device?.makeCommandQueue()
        if let device {
            compileShadersIfPossible(device: device)
        }
    }

    private func compileShadersIfPossible(device: MTLDevice) {
        do {
            let source = try Self.loadBundledShaderSource()
            let library = try device.makeLibrary(source: source, options: nil)

            guard
                let cellVert = library.makeFunction(name: "fog_pass1_cell_vertex"),
                let capVert = library.makeFunction(name: "fog_pass1_capsule_vertex"),
                let cutoutFrag = library.makeFunction(name: "fog_pass1_cutout_fragment"),
                let pass2Vert = library.makeFunction(name: "fog_pass2_fullscreen_vertex"),
                let pass2Frag = library.makeFunction(name: "fog_pass2_composite_fragment")
            else {
                return
            }

            // Pass 1: half-res R8 cutout with MIN blending so overlapping explored regions
            // union smoothly (0.0 = revealed, 1.0 = full fog).
            let cellDesc = MTLRenderPipelineDescriptor()
            cellDesc.vertexFunction = cellVert
            cellDesc.fragmentFunction = cutoutFrag
            cellDesc.colorAttachments[0].pixelFormat = .r8Unorm
            cellDesc.colorAttachments[0].isBlendingEnabled = true
            cellDesc.colorAttachments[0].rgbBlendOperation = .min
            cellDesc.colorAttachments[0].alphaBlendOperation = .min
            cellDesc.colorAttachments[0].sourceRGBBlendFactor = .one
            cellDesc.colorAttachments[0].destinationRGBBlendFactor = .one
            cellDesc.colorAttachments[0].sourceAlphaBlendFactor = .one
            cellDesc.colorAttachments[0].destinationAlphaBlendFactor = .one
            self.pass1CellPipeline = try device.makeRenderPipelineState(descriptor: cellDesc)

            let capDesc = MTLRenderPipelineDescriptor()
            capDesc.vertexFunction = capVert
            capDesc.fragmentFunction = cutoutFrag
            capDesc.colorAttachments[0].pixelFormat = .r8Unorm
            capDesc.colorAttachments[0].isBlendingEnabled = true
            capDesc.colorAttachments[0].rgbBlendOperation = .min
            capDesc.colorAttachments[0].alphaBlendOperation = .min
            capDesc.colorAttachments[0].sourceRGBBlendFactor = .one
            capDesc.colorAttachments[0].destinationRGBBlendFactor = .one
            capDesc.colorAttachments[0].sourceAlphaBlendFactor = .one
            capDesc.colorAttachments[0].destinationAlphaBlendFactor = .one
            self.pass1CapsulePipeline = try device.makeRenderPipelineState(descriptor: capDesc)

            // Pass 2: fullscreen atmospheric fog blend over roads and 3D buildings.
            let pass2Desc = MTLRenderPipelineDescriptor()
            pass2Desc.vertexFunction = pass2Vert
            pass2Desc.fragmentFunction = pass2Frag
            pass2Desc.colorAttachments[0].pixelFormat = .bgra8Unorm
            pass2Desc.colorAttachments[0].isBlendingEnabled = true
            pass2Desc.colorAttachments[0].rgbBlendOperation = .add
            pass2Desc.colorAttachments[0].alphaBlendOperation = .add
            pass2Desc.colorAttachments[0].sourceRGBBlendFactor = .sourceAlpha
            pass2Desc.colorAttachments[0].destinationRGBBlendFactor = .oneMinusSourceAlpha
            pass2Desc.colorAttachments[0].sourceAlphaBlendFactor = .one
            pass2Desc.colorAttachments[0].destinationAlphaBlendFactor = .oneMinusSourceAlpha
            self.pass2CompositePipeline = try device.makeRenderPipelineState(descriptor: pass2Desc)

            let samplerDesc = MTLSamplerDescriptor()
            samplerDesc.minFilter = .linear
            samplerDesc.magFilter = .linear
            samplerDesc.sAddressMode = .clampToEdge
            samplerDesc.tAddressMode = .clampToEdge
            self.linearSampler = device.makeSamplerState(descriptor: samplerDesc)
            self.isMetalPipelineCompiled = true
        } catch {
            self.isMetalPipelineCompiled = false
        }
    }

    private func ensureHalfResR8Texture(width: Int, height: Int) -> MTLTexture? {
        guard let device else { return nil }
        if let existing = r8Texture, existing.width == width, existing.height == height {
            return existing
        }
        let desc = MTLTextureDescriptor.texture2DDescriptor(
            pixelFormat: .r8Unorm,
            width: width,
            height: height,
            mipmapped: false
        )
        desc.usage = [.renderTarget, .shaderRead]
        desc.storageMode = .private
        let texture = device.makeTexture(descriptor: desc)
        r8Texture = texture
        return texture
    }
    #else
    public let isMetalPipelineCompiled: Bool = false
    public init() {}
    #endif

    /// Executes Pass 1 (half-res `r8Unorm` cutout) ONLY when geometry is dirty, viewport resized,
    /// or no mask has been rendered yet. Returns `true` if Pass 1 ran, `false` if skipped.
    @discardableResult
    public func updatePass1IfNeeded(
        geometry: FogGeometryBuffer,
        visualConfig: FogVisualConfig,
        viewportPixels: (width: Int, height: Int),
        anchoredMvp: simd_float4x4,
        forceRedraw: Bool = false
    ) -> Bool {
        let halfW = max(1, viewportPixels.width / 2)
        let halfH = max(1, viewportPixels.height / 2)
        let sizeChanged = (halfW != lastMaskWidth || halfH != lastMaskHeight)
        let signature = RenderedGeometrySignature(geometry)
        let contentChanged = (lastRenderedSignature != signature)
        let newDirtyGeometry = geometry.isDirty && (!hasRenderedOnce || geometry.generationId != lastRenderedGeneration)
        let mvpChanged: Bool
        if let prevMvp = lastRenderedAnchoredMvp {
            mvpChanged = FogProjectionMath.matricesDiffer(prevMvp, anchoredMvp)
        } else {
            mvpChanged = true
        }

        let needsRender = forceRedraw || !hasRenderedOnce || sizeChanged || mvpChanged || newDirtyGeometry || contentChanged
        if !needsRender {
            lastPass1Skipped = true
            latestDescriptor = FogVisibilityMaskDescriptor(
                width: halfW,
                height: halfH,
                resolutionScale: 0.5,
                generationId: geometry.generationId,
                anchorMercatorX: geometry.anchorMercatorX,
                anchorMercatorY: geometry.anchorMercatorY,
                zoom: geometry.zoom,
                pass1RenderCount: pass1RenderCount,
                lastPass1Skipped: true
            )
            return false
        }

        #if canImport(Metal)
        if isMetalPipelineCompiled,
           let device,
           let queue = commandQueue,
           let targetTex = ensureHalfResR8Texture(width: halfW, height: halfH),
           let cmdBuf = queue.makeCommandBuffer()
        {
            encodePass1(
                commandBuffer: cmdBuf,
                device: device,
                targetTexture: targetTex,
                geometry: geometry,
                visualConfig: visualConfig,
                anchoredMvp: anchoredMvp
            )
            cmdBuf.commit()
            cmdBuf.waitUntilCompleted()
        }
        #endif

        lastMaskWidth = halfW
        lastMaskHeight = halfH
        lastRenderedGeneration = geometry.generationId
        lastRenderedSignature = signature
        lastRenderedAnchoredMvp = anchoredMvp
        hasRenderedOnce = true
        pass1RenderCount += 1
        lastPass1Skipped = false

        latestDescriptor = FogVisibilityMaskDescriptor(
            width: halfW,
            height: halfH,
            resolutionScale: 0.5,
            generationId: geometry.generationId,
            anchorMercatorX: geometry.anchorMercatorX,
            anchorMercatorY: geometry.anchorMercatorY,
            zoom: geometry.zoom,
            pass1RenderCount: pass1RenderCount,
            lastPass1Skipped: false
        )
        return true
    }

    #if canImport(Metal)
    private func encodePass1(
        commandBuffer: MTLCommandBuffer,
        device: MTLDevice,
        targetTexture: MTLTexture,
        geometry: FogGeometryBuffer,
        visualConfig: FogVisualConfig,
        anchoredMvp: simd_float4x4
    ) {
        let passDesc = MTLRenderPassDescriptor()
        passDesc.colorAttachments[0].texture = targetTexture
        passDesc.colorAttachments[0].loadAction = .clear
        // 1.0 in R8 = unexplored fog; Pass 1 cuts explored areas toward 0.0 via MIN blending.
        passDesc.colorAttachments[0].clearColor = MTLClearColor(red: 1.0, green: 0.0, blue: 0.0, alpha: 1.0)
        passDesc.colorAttachments[0].storeAction = .store

        guard let encoder = commandBuffer.makeRenderCommandEncoder(descriptor: passDesc) else {
            return
        }

        var uniforms = FogPass1UniformsPayload(
            anchoredMvp: anchoredMvp,
            edgeSoftness: Float(visualConfig.edgeSoftness)
        )

        if geometry.culledCellCount > 0,
           let cellPipe = pass1CellPipeline,
           !geometry.cellVerticesXYR.isEmpty
        {
            let byteLen = geometry.cellVerticesXYR.count * MemoryLayout<Float>.stride
            if let cellBuf = geometry.cellVerticesXYR.withUnsafeBytes({ raw in
                device.makeBuffer(bytes: raw.baseAddress!, length: byteLen, options: .storageModeShared)
            }) {
                encoder.setRenderPipelineState(cellPipe)
                encoder.setVertexBuffer(cellBuf, offset: 0, index: 0)
                encoder.setVertexBytes(&uniforms, length: MemoryLayout<FogPass1UniformsPayload>.stride, index: 1)
                encoder.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 6, instanceCount: geometry.culledCellCount)
            }
        }

        if geometry.culledCapsuleCount > 0,
           let capPipe = pass1CapsulePipeline,
           !geometry.capsuleVertices.isEmpty
        {
            let byteLen = geometry.capsuleVertices.count * MemoryLayout<Float>.stride
            if let capBuf = geometry.capsuleVertices.withUnsafeBytes({ raw in
                device.makeBuffer(bytes: raw.baseAddress!, length: byteLen, options: .storageModeShared)
            }) {
                encoder.setRenderPipelineState(capPipe)
                encoder.setVertexBuffer(capBuf, offset: 0, index: 0)
                encoder.setVertexBytes(&uniforms, length: MemoryLayout<FogPass1UniformsPayload>.stride, index: 1)
                encoder.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 6, instanceCount: geometry.culledCapsuleCount)
            }
        }

        encoder.endEncoding()
    }

    /// Encodes Pass 2 fullscreen Fog of War blend into an active MapLibre Metal render encoder.
    public func encodePass2(
        encoder: MTLRenderCommandEncoder,
        visualConfig: FogVisualConfig,
        renderBudget: RenderBudgetMode,
        shimmerTimeSeconds: Float
    ) {
        guard
            let pass2Pipe = pass2CompositePipeline,
            let maskTex = r8Texture,
            let sampler = linearSampler
        else {
            return
        }

        let animateShimmer = visualConfig.shimmerEnabled && renderBudget.allowsContinuousAnimation
        var uniforms = FogPass2UniformsPayload(
            fogTintRgba: SIMD4<Float>(
                visualConfig.fogTintRgba.r,
                visualConfig.fogTintRgba.g,
                visualConfig.fogTintRgba.b,
                visualConfig.fogTintRgba.a
            ),
            opacity: Float(visualConfig.opacity),
            shimmerTime: animateShimmer ? shimmerTimeSeconds : 0.0,
            shimmerAmplitude: animateShimmer ? 0.025 : 0.0
        )

        encoder.setRenderPipelineState(pass2Pipe)
        encoder.setFragmentTexture(maskTex, index: 0)
        encoder.setFragmentSamplerState(sampler, index: 0)
        encoder.setFragmentBytes(&uniforms, length: MemoryLayout<FogPass2UniformsPayload>.stride, index: 0)
        encoder.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
    }
    #endif

    /// Marks the offscreen R8 mask dirty so the next frame forces a Pass 1 redraw (e.g. style reload).
    public func invalidateMask() {
        hasRenderedOnce = false
        lastRenderedSignature = nil
        lastRenderedAnchoredMvp = nil
    }
}
