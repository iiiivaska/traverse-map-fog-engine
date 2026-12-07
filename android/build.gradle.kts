plugins {
    id("com.android.library") version "8.8.2"
    id("org.jetbrains.kotlin.android") version "2.1.20"
}

group = "com.traverse.sdk"
version = "0.2.0-SNAPSHOT"

android {
    namespace = "com.traverse.mapfog"
    compileSdk = 35
    // Locked to Android NDK r28 to match org.maplibre.gl:android-sdk-opengl:13.8.0 (c++_static, #34)
    ndkVersion = "28.0.13004108"

    defaultConfig {
        minSdk = 28
        consumerProguardFiles("consumer-rules.pro")

        externalNativeBuild {
            cmake {
                // Isolated libtraverse_mapfog_gl.so uses c++_static matching libmaplibre.so (ADR-005 §3.1)
                arguments(
                    "-DANDROID_STL=c++_static",
                    "-DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON",
                )
                abiFilters("arm64-v8a", "x86_64")
            }
        }
    }

    buildFeatures {
        prefab = true
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }
}

dependencies {
    // Locked by #34 & ADR-002: OpenGL ES backend (Vulkan rejected due to CustomLayerHost ABI gap)
    api("org.maplibre.gl:android-sdk-opengl:13.8.0")
    testImplementation("junit:junit:4.13.2")
}
