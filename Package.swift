// swift-tools-version: 5.9
import PackageDescription

let package = Package(
    name: "TraVerseMapFogEngine",
    platforms: [
        .iOS(.v16),
        .macOS(.v13),
    ],
    products: [
        .library(
            name: "MapFogEngine",
            targets: ["MapFogEngine"]
        ),
    ],
    targets: [
        .target(
            name: "CFogPrep",
            path: "fog-prep",
            exclude: [
                "CMakeLists.txt",
                "exports",
                "tests",
            ],
            sources: [
                "src/fog_core.cpp",
                "src/fog_log.cpp",
            ],
            publicHeadersPath: "include",
            cxxSettings: [
                .headerSearchPath("include"),
                .headerSearchPath("src"),
            ]
        ),
        .target(
            name: "MapFogEngine",
            dependencies: ["CFogPrep"],
            path: "ios/Sources/MapFogEngine",
            resources: [
                .copy("Shaders/FogOfWar.metal"),
            ]
        ),
        .testTarget(
            name: "MapFogEngineTests",
            dependencies: ["MapFogEngine"],
            path: "ios/Tests/MapFogEngineTests"
        ),
    ],
    cxxLanguageStandard: .cxx20
)
