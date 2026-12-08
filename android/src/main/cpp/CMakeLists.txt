cmake_minimum_required(VERSION 3.22)

project(TraVerseMapFogGLAdapter
    VERSION 1.0.0
    DESCRIPTION "Isolated Android OpenGL ES CustomLayerHost adapter (NDK r28, c++_static, 16 KB)"
    LANGUAGES CXX
)

# Isolated libtraverse_mapfog_gl.so (ADR-005 §3.1 B1-split):
# - Compiled with NDK r28 + c++_static matching org.maplibre.gl:android-sdk-opengl:13.8.0
# - Accepts only flat C11 POD geometry handles (zero C++ STL objects cross .so boundaries)
# - Strictly 16 KB PT_LOAD aligned (-Wl,-z,max-page-size=16384)
add_library(traverse_mapfog_gl SHARED
    mapfog_gl_adapter.cpp
)

target_include_directories(traverse_mapfog_gl PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_compile_features(traverse_mapfog_gl PRIVATE cxx_std_20)
set_target_properties(traverse_mapfog_gl PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
    target_compile_options(traverse_mapfog_gl PRIVATE
        -fvisibility=hidden
        -fvisibility-inlines-hidden
        -Wall
        -Wextra
        -Wpedantic
    )
    if(NOT APPLE)
        target_compile_options(traverse_mapfog_gl PRIVATE
            -ffunction-sections
            -fdata-sections
        )
    endif()
    if(TV_FOG_ENABLE_ASAN)
        target_compile_options(traverse_mapfog_gl PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(traverse_mapfog_gl PRIVATE -fsanitize=address,undefined)
    elseif(TV_FOG_ENABLE_TSAN)
        target_compile_options(traverse_mapfog_gl PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(traverse_mapfog_gl PRIVATE -fsanitize=thread)
    endif()
endif()

if(UNIX AND NOT APPLE AND NOT TV_FOG_ENABLE_ASAN AND NOT TV_FOG_ENABLE_TSAN)
    set(GL_EXPORTS "${CMAKE_CURRENT_SOURCE_DIR}/fog_gl_exports.map")
    target_link_options(traverse_mapfog_gl PRIVATE
        "-Wl,--version-script=${GL_EXPORTS}"
        "-Wl,--gc-sections"
        "-Wl,-z,max-page-size=16384"
    )
    set_target_properties(traverse_mapfog_gl PROPERTIES
        LINK_DEPENDS "${GL_EXPORTS}"
    )
endif()

if(ANDROID)
    find_package(MapLibreAndroid CONFIG QUIET)
    find_library(GLES3_LIB GLESv3)
    find_library(EGL_LIB EGL)
    find_library(LOG_LIB log)
    if(TARGET MapLibreAndroid::maplibre)
        target_link_libraries(traverse_mapfog_gl PRIVATE MapLibreAndroid::maplibre)
    endif()
    target_link_libraries(traverse_mapfog_gl PRIVATE ${GLES3_LIB} ${EGL_LIB} ${LOG_LIB})
else()
    option(TV_FOG_GL_BUILD_HOST_TESTS "Build host regression tests for GL adapter" ON)
    if(TV_FOG_GL_BUILD_HOST_TESTS)
        enable_testing()
        add_executable(mapfog_gl_adapter_test
            tests/mapfog_gl_adapter_test.cpp
        )
        target_link_libraries(mapfog_gl_adapter_test PRIVATE traverse_mapfog_gl)
        target_compile_features(mapfog_gl_adapter_test PRIVATE cxx_std_20)
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
            if(TV_FOG_ENABLE_ASAN)
                target_compile_options(mapfog_gl_adapter_test PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
                target_link_options(mapfog_gl_adapter_test PRIVATE -fsanitize=address,undefined)
            elseif(TV_FOG_ENABLE_TSAN)
                target_compile_options(mapfog_gl_adapter_test PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
                target_link_options(mapfog_gl_adapter_test PRIVATE -fsanitize=thread)
            endif()
        endif()
        add_test(NAME mapfog_gl_adapter_test COMMAND mapfog_gl_adapter_test)
    endif()
endif()
