import CFogPrep
import Foundation
#if canImport(Metal)
import Metal
#endif

/// Adaptive render-budget policy protecting battery life during handlebar HUD and pocket recording.
public enum RenderBudgetMode: Sendable, Equatable {
    case interactive60Fps
    case hudCruise20Fps
    case background0Fps

    /// Compatibility aliases for uppercase FPS naming.
    public static let interactive60FPS: RenderBudgetMode = .interactive60Fps
    public static let hudCruise20FPS: RenderBudgetMode = .hudCruise20Fps
    public static let background0FPS: RenderBudgetMode = .background0Fps

    /// Target maximum frame rate in frames per second.
    public var targetFramesPerSecond: Int {
        switch self {
        case .interactive60Fps:
            return 60
        case .hudCruise20Fps:
            return 20
        case .background0Fps:
            return 0
        }
    }

    /// Continuous shader shimmer is only permitted during interactive browsing.
    public var allowsContinuousAnimation: Bool {
        self == .interactive60Fps
    }
}

/// Neutral RGBA color payload matching the map/fog token bridge schema (`r, g, b, a` in `0...1`).
public struct FogTintRGBA: Sendable, Equatable {
    public let r: Float
    public let g: Float
    public let b: Float
    public let a: Float

    public init(r: Float, g: Float, b: Float, a: Float = 1.0) {
        self.r = min(max(r, 0.0), 1.0)
        self.g = min(max(g, 0.0), 1.0)
        self.b = min(max(b, 0.0), 1.0)
        self.a = min(max(a, 0.0), 1.0)
    }

    /// Atlas Light fog preset (`#D6DCE6C7`, alpha `0.78`).
    public static let atlasLightFog = FogTintRGBA(r: 0.839216, g: 0.862745, b: 0.901961, a: 0.780392)
    /// Atlas Dark fog preset (`#0B0E14CC`, alpha `0.80`).
    public static let atlasDarkFog = FogTintRGBA(r: 0.043137, g: 0.054902, b: 0.078431, a: 0.80)
    /// High-contrast Sunlight HUD fog preset (`#C8D0DCB8`, alpha `0.72`).
    public static let sunlightHudFog = FogTintRGBA(r: 0.784314, g: 0.815686, b: 0.862745, a: 0.721569)
}

/// Visual configuration for the single-pass Fog of War composite.
/// Enforces ADR-002 opacity bounds (`0.70...0.85`) and forces static fog during active recording.
public struct FogVisualConfig: Sendable, Equatable {
    public static let minOpacity: Double = 0.70
    public static let maxOpacity: Double = 0.85

    public let opacity: Double
    public let edgeSoftness: Double
    public let fogTintRgba: FogTintRGBA
    public let isRecordingActive: Bool
    public let requestedShimmerEnabled: Bool

    /// Effective shimmer flag: ALWAYS `false` while `isRecordingActive == true` (static fog).
    public var shimmerEnabled: Bool {
        isRecordingActive ? false : requestedShimmerEnabled
    }

    public init(
        opacity: Double = 0.78,
        edgeSoftness: Double = 0.25,
        fogTintRgba: FogTintRGBA = .atlasLightFog,
        isRecordingActive: Bool = false,
        shimmerEnabled: Bool = false
    ) {
        self.opacity = min(max(opacity, Self.minOpacity), Self.maxOpacity)
        self.edgeSoftness = min(max(edgeSoftness, 0.0), 1.0)
        self.fogTintRgba = fogTintRgba
        self.isRecordingActive = isRecordingActive
        self.requestedShimmerEnabled = shimmerEnabled
    }

    /// Returns a copy with `isRecordingActive` updated, preserving requested shimmer preference.
    public func withRecordingActive(_ active: Bool) -> FogVisualConfig {
        FogVisualConfig(
            opacity: opacity,
            edgeSoftness: edgeSoftness,
            fogTintRgba: fogTintRgba,
            isRecordingActive: active,
            shimmerEnabled: requestedShimmerEnabled
        )
    }
}

public struct GeoCoordinate: Sendable, Equatable {
    public let latitude: Double
    public let longitude: Double

    public init(latitude: Double, longitude: Double) {
        self.latitude = min(max(latitude, -90.0), 90.0)
        self.longitude = min(max(longitude, -180.0), 180.0)
    }
}

public struct GeoBoundingBox: Sendable, Equatable {
    public let minLat: Double
    public let maxLat: Double
    public let minLon: Double
    public let maxLon: Double

    public init(minLat: Double, maxLat: Double, minLon: Double, maxLon: Double) {
        self.minLat = min(minLat, maxLat)
        self.maxLat = max(minLat, maxLat)
        self.minLon = min(minLon, maxLon)
        self.maxLon = max(minLon, maxLon)
    }
}

/// 2.5D tilted camera pose (pitch strictly clamped to `0...60` degrees).
public struct CameraPose: Sendable, Equatable {
    public static let minPitchDeg: Double = 0.0
    public static let maxPitchDeg: Double = 60.0

    public let center: GeoCoordinate
    public let zoom: Double
    public let bearingDeg: Double
    public let pitchDeg: Double
    public let buildings3DEnabled: Bool
    public let reliefEnabled: Bool

    public init(
        center: GeoCoordinate,
        zoom: Double,
        bearingDeg: Double = 0.0,
        pitchDeg: Double = 0.0,
        buildings3DEnabled: Bool = true,
        reliefEnabled: Bool = false
    ) {
        self.center = center
        self.zoom = min(max(zoom, 0.0), 24.0)
        self.bearingDeg = bearingDeg
        self.pitchDeg = min(max(pitchDeg, Self.minPitchDeg), Self.maxPitchDeg)
        self.buildings3DEnabled = buildings3DEnabled
        self.reliefEnabled = reliefEnabled
    }
}

public struct StyledPolyline: Sendable, Equatable {
    public let id: String
    public let coordinates: [GeoCoordinate]
    public let strokeRgba: FogTintRGBA
    public let widthPt: Double
    public let dashed: Bool
    public let zOrder: Int

    public init(
        id: String,
        coordinates: [GeoCoordinate],
        strokeRgba: FogTintRGBA,
        widthPt: Double = 4.0,
        dashed: Bool = false,
        zOrder: Int = 0
    ) {
        self.id = id
        self.coordinates = coordinates
        self.strokeRgba = strokeRgba
        self.widthPt = max(widthPt, 0.5)
        self.dashed = dashed
        self.zOrder = zOrder
    }
}

public struct GeoMarker: Sendable, Equatable {
    public let id: String
    public let coordinate: GeoCoordinate
    public let iconId: String
    public let tintRgba: FogTintRGBA
    public let rotationDeg: Double
    public let zOrder: Int

    public init(
        id: String,
        coordinate: GeoCoordinate,
        iconId: String,
        tintRgba: FogTintRGBA = FogTintRGBA(r: 1, g: 1, b: 1, a: 1),
        rotationDeg: Double = 0.0,
        zOrder: Int = 0
    ) {
        self.id = id
        self.coordinate = coordinate
        self.iconId = iconId
        self.tintRgba = tintRgba
        self.rotationDeg = rotationDeg
        self.zOrder = zOrder
    }
}

public struct FogCellInput: Sendable, Equatable {
    public let cellId: UInt64
    public let parentBucketId: UInt64
    public let centerLat: Double
    public let centerLon: Double
    public let radiusMeters: Float

    public init(
        cellId: UInt64,
        parentBucketId: UInt64,
        centerLat: Double,
        centerLon: Double,
        radiusMeters: Float = 76.0
    ) {
        self.cellId = cellId
        self.parentBucketId = parentBucketId
        self.centerLat = centerLat
        self.centerLon = centerLon
        self.radiusMeters = radiusMeters
    }

    internal var cStruct: tv_fog_cell_input_t {
        tv_fog_cell_input_t(
            cell_id: cellId,
            parent_bucket_id: parentBucketId,
            center_lat: centerLat,
            center_lon: centerLon,
            radius_m: radiusMeters,
            reserved: 0
        )
    }
}

public struct FogCorridorPoint: Sendable, Equatable {
    public let lat: Double
    public let lon: Double
    public let radiusMeters: Float
    public let isSegmentBreak: Bool

    public init(
        lat: Double,
        lon: Double,
        radiusMeters: Float = 50.0,
        isSegmentBreak: Bool = false
    ) {
        self.lat = lat
        self.lon = lon
        self.radiusMeters = radiusMeters
        self.isSegmentBreak = isSegmentBreak
    }

    internal var cStruct: tv_fog_corridor_point_t {
        tv_fog_corridor_point_t(
            lat: lat,
            lon: lon,
            radius_m: radiusMeters,
            segment_break: isSegmentBreak ? 1 : 0
        )
    }
}

public enum FogLodMode: UInt32, Sendable, Equatable {
    case clusters = 0
    case detail = 1
}

/// Immutable Swift snapshot copied from a refcounted `tv_fog_geometry_t` buffer slot.
public struct FogGeometryBuffer: Sendable, Equatable {
    public let generationId: UInt64
    public let anchorMercatorX: Double
    public let anchorMercatorY: Double
    public let zoom: Double
    public let cellVerticesXYR: [Float]
    public let capsuleVertices: [Float]
    public let culledCellCount: Int
    public let culledCapsuleCount: Int
    public let lodMode: FogLodMode
    public let isDirty: Bool
    public let staleDiscardedCount: UInt32
    public let dataVersion: UInt64
    public let prepTimeMicros: UInt64

    internal init(cGeometry: tv_fog_geometry_t) {
        self.generationId = cGeometry.generation_id
        self.anchorMercatorX = cGeometry.anchor_mercator_x
        self.anchorMercatorY = cGeometry.anchor_mercator_y
        self.zoom = cGeometry.zoom
        self.culledCellCount = Int(cGeometry.culled_cell_count)
        self.culledCapsuleCount = Int(cGeometry.culled_capsule_count)

        let cellFloatCount = Int(cGeometry.culled_cell_count) * Int(TV_FOG_CELL_FLOAT_STRIDE)
        if let ptr = cGeometry.cell_vertices_xyr, cellFloatCount > 0 {
            self.cellVerticesXYR = Array(UnsafeBufferPointer(start: ptr, count: cellFloatCount))
        } else {
            self.cellVerticesXYR = []
        }

        let capFloatCount = Int(cGeometry.culled_capsule_count) * Int(TV_FOG_CAPSULE_FLOAT_STRIDE)
        if let ptr = cGeometry.capsule_vertices, capFloatCount > 0 {
            self.capsuleVertices = Array(UnsafeBufferPointer(start: ptr, count: capFloatCount))
        } else {
            self.capsuleVertices = []
        }

        self.lodMode = FogLodMode(rawValue: cGeometry.lod_mode) ?? .detail
        self.isDirty = cGeometry.dirty != 0
        self.staleDiscardedCount = cGeometry.stale_discarded_count
        self.dataVersion = cGeometry.data_version
        self.prepTimeMicros = cGeometry.prep_time_us
    }
}

/// Descriptor for the half-resolution R8 visibility texture produced by Pass 1.
public struct FogVisibilityMaskDescriptor: Sendable, Equatable {
    public let width: Int
    public let height: Int
    public let resolutionScale: Double
    public let generationId: UInt64
    public let anchorMercatorX: Double
    public let anchorMercatorY: Double
    public let zoom: Double
    public let pass1RenderCount: UInt64
    public let lastPass1Skipped: Bool

    public init(
        width: Int,
        height: Int,
        resolutionScale: Double = 0.5,
        generationId: UInt64,
        anchorMercatorX: Double,
        anchorMercatorY: Double,
        zoom: Double,
        pass1RenderCount: UInt64,
        lastPass1Skipped: Bool
    ) {
        self.width = width
        self.height = height
        self.resolutionScale = resolutionScale
        self.generationId = generationId
        self.anchorMercatorX = anchorMercatorX
        self.anchorMercatorY = anchorMercatorY
        self.zoom = zoom
        self.pass1RenderCount = pass1RenderCount
        self.lastPass1Skipped = lastPass1Skipped
    }
}

/// Future-proof `v1.1` visibility mask interface (ADR-002 §2.2) exposing the half-res R8
/// cutout buffer in world/tile coordinates so 3D DEM terrain draping can consume it directly.
public protocol FogVisibilityProducer: AnyObject {
    var producerId: UUID { get }
    var latestVisibilityMaskDescriptor: FogVisibilityMaskDescriptor? { get }
    #if canImport(Metal)
    var latestVisibilityTexture: MTLTexture? { get }
    #endif
}

public enum MapFogEngineError: Error, Equatable {
    case nativeCreationFailed(UInt32)
    case invalidArgument
    case outOfMemory
    case staleGeneration
    case noBufferReady
    case busy
    case shaderResourceMissing
    case metalCompilationFailed(String)

    internal static func from(_ status: tv_fog_status_t) -> MapFogEngineError? {
        switch status {
        case TV_FOG_OK:
            return nil
        case TV_FOG_ERR_INVALID_ARG:
            return .invalidArgument
        case TV_FOG_ERR_OUT_OF_MEMORY:
            return .outOfMemory
        case TV_FOG_ERR_STALE_GENERATION:
            return .staleGeneration
        case TV_FOG_ERR_NO_BUFFER_READY:
            return .noBufferReady
        case TV_FOG_ERR_BUSY:
            return .busy
        default:
            return .nativeCreationFailed(status.rawValue)
        }
    }
}

public enum MapFogEngineABI {
    public static var version: UInt32 {
        tv_fog_abi_version()
    }

    public static var h3MajorPin: UInt32 {
        tv_fog_h3_pin_major()
    }

    public static func allocateZeroedByteCount(_ count: Int) -> Int? {
        guard count > 0 else { return nil }
        var buf = tv_fog_buffer_t(data: nil, len: 0)
        let status = tv_fog_buffer_alloc(count, &buf)
        guard status == TV_FOG_OK else { return nil }
        defer { tv_fog_buffer_free(&buf) }
        return buf.len
    }
}
