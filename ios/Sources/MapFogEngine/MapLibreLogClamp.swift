import CFogPrep
import Foundation

#if canImport(MapLibre)
import MapLibre
#endif

public enum MapLibreLogProfile: Sendable {
    case release
    case betaDiagnostic
    case debug

    var cProfile: tv_fog_log_profile_t {
        switch self {
        case .release: return TV_FOG_PROFILE_RELEASE
        case .betaDiagnostic: return TV_FOG_PROFILE_BETA_DIAGNOSTIC
        case .debug: return TV_FOG_PROFILE_DEBUG
        }
    }
}

public enum MapLibreLogSeverity: Int32, Sendable {
    case debug = 1
    case info = 2
    case warning = 3
    case error = 4

    var cLevel: tv_fog_log_level_t {
        switch self {
        case .debug: return TV_FOG_LOG_DEBUG
        case .info: return TV_FOG_LOG_INFO
        case .warning: return TV_FOG_LOG_WARN
        case .error: return TV_FOG_LOG_ERROR
        }
    }
}

/// Intercepts MapLibre Native logs into numeric `sdk.fog.maplibre` events, discarding raw URLs,
/// tile coordinates (`z/x/y`), and free-text messages while hard-clamping Release to `ERROR` (ADR-006 §3.3).
public enum MapLibreLogClamp {
    public static func configure(profile: MapLibreLogProfile) {
        tv_fog_log_set_runtime_profile(profile.cProfile)
        #if canImport(MapLibre)
        let config = MLNLoggingConfiguration.shared
        switch profile {
        case .release:
            config.loggingLevel = .error
        case .betaDiagnostic:
            config.loggingLevel = .warning
        case .debug:
            config.loggingLevel = .info
        }
        config.loggingBlock = { level, _ /* filePath */, _ /* line */, message in
            let severity: MapLibreLogSeverity
            switch level {
            case .error, .fault:
                severity = .error
            case .warning:
                severity = .warning
            case .info:
                severity = .info
            default:
                severity = .debug
            }
            ingestMapLibreLog(severity: severity, rawMessage: message, statusCode: 0)
        }
        #endif
    }

    public static func classifyCategory(rawMessage: String) -> UInt32 {
        let lowered = rawMessage.lowercased()
        if lowered.contains("tile") || lowered.contains("pmtiles") || lowered.contains("http") {
            return 1
        }
        if lowered.contains("style") || lowered.contains("glyph") || lowered.contains("sprite") {
            return 2
        }
        if lowered.contains("metal") || lowered.contains("shader") || lowered.contains("gl") {
            return 3
        }
        return 0
    }

    public static func ingestMapLibreLog(
        severity: MapLibreLogSeverity,
        rawMessage: String,
        statusCode: Int32 = 0
    ) {
        // INVARIANT (ADR-006 §3.3): rawMessage (may contain URLs or z/x/y tiles) is never forwarded.
        let categoryCode = classifyCategory(rawMessage: rawMessage)
        tv_fog_maplibre_ingest_event(severity.cLevel, categoryCode, statusCode)
    }
}
