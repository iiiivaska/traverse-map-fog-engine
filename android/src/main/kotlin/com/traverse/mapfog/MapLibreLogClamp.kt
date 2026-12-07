package com.traverse.mapfog

import org.maplibre.android.log.Logger
import org.maplibre.android.log.LoggerDefinition

public enum class MapLibreLogProfile(public val verbosity: Int) {
    RELEASE(Logger.ERROR),
    BETA_DIAGNOSTIC(Logger.WARN),
    DEBUG(Logger.INFO),
}

public fun interface MapLibreNumericLogSink {
    public fun onNumericEvent(severityCode: Int, categoryCode: Int, statusCode: Int)
}

/**
 * Intercepts MapLibre Native Android [Logger] output, discards raw URLs, tile `z/x/y` paths,
 * and free-text messages, and hard-clamps Release verbosity to `ERROR` (ADR-006 §3.3).
 */
public object MapLibreLogClamp {
    public const val SEVERITY_DEBUG: Int = 1
    public const val SEVERITY_INFO: Int = 2
    public const val SEVERITY_WARN: Int = 3
    public const val SEVERITY_ERROR: Int = 4

    public const val CATEGORY_GENERAL: Int = 0
    public const val CATEGORY_TILE: Int = 1
    public const val CATEGORY_STYLE: Int = 2
    public const val CATEGORY_GL: Int = 3

    @Volatile
    private var activeProfile: MapLibreLogProfile = MapLibreLogProfile.RELEASE

    @Volatile
    private var numericSink: MapLibreNumericLogSink? = null

    public fun configure(
        profile: MapLibreLogProfile,
        sink: MapLibreNumericLogSink? = null,
    ) {
        activeProfile = profile
        numericSink = sink
        Logger.setVerbosity(profile.verbosity)
        Logger.setLoggerDefinition(ClampLoggerDefinition)
    }

    public fun classifyCategory(rawMessage: String?): Int {
        if (rawMessage.isNullOrEmpty()) return CATEGORY_GENERAL
        val lowered = rawMessage.lowercase()
        return when {
            lowered.contains("tile") || lowered.contains("pmtiles") || lowered.contains("http") -> CATEGORY_TILE
            lowered.contains("style") || lowered.contains("glyph") || lowered.contains("sprite") -> CATEGORY_STYLE
            lowered.contains("gles") || lowered.contains("shader") || lowered.contains("egl") || lowered.contains("gl_") -> CATEGORY_GL
            else -> CATEGORY_GENERAL
        }
    }

    internal fun dispatch(severityCode: Int, rawMessage: String?, statusCode: Int = 0) {
        val minSeverity = when (activeProfile) {
            MapLibreLogProfile.RELEASE -> SEVERITY_ERROR
            MapLibreLogProfile.BETA_DIAGNOSTIC -> SEVERITY_WARN
            MapLibreLogProfile.DEBUG -> SEVERITY_INFO
        }
        if (severityCode < minSeverity) return
        // INVARIANT (ADR-006 §3.3): never forward rawMessage/URLs/tile coordinates; emit numeric codes only.
        val categoryCode = classifyCategory(rawMessage)
        numericSink?.onNumericEvent(severityCode, categoryCode, statusCode)
    }

    private object ClampLoggerDefinition : LoggerDefinition {
        override fun v(tag: String, msg: String) = Unit
        override fun v(tag: String, msg: String, tr: Throwable) = Unit
        override fun d(tag: String, msg: String) = dispatch(SEVERITY_DEBUG, msg)
        override fun d(tag: String, msg: String, tr: Throwable) = dispatch(SEVERITY_DEBUG, msg)
        override fun i(tag: String, msg: String) = dispatch(SEVERITY_INFO, msg)
        override fun i(tag: String, msg: String, tr: Throwable) = dispatch(SEVERITY_INFO, msg)
        override fun w(tag: String, msg: String) = dispatch(SEVERITY_WARN, msg)
        override fun w(tag: String, msg: String, tr: Throwable) = dispatch(SEVERITY_WARN, msg)
        override fun e(tag: String, msg: String) = dispatch(SEVERITY_ERROR, msg)
        override fun e(tag: String, msg: String, tr: Throwable) = dispatch(SEVERITY_ERROR, msg, 1)
    }
}
