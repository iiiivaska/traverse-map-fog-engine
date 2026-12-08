cmake_minimum_required(VERSION 3.22)

project(TraVerseFogPrep
    VERSION 1.0.0
    DESCRIPTION "Autonomous C++20/C11 worker-thread viewport culling and LOD module for map-fog-engine"
    LANGUAGES C CXX
)

option(TRAVERSE_UNIFIED_BUILD "Build as OBJECT library for unified TraVerseNativeCore linking" OFF)
option(TV_FOG_BUILD_TESTS "Build standalone fog-prep smoke and stress tests" ON)
option(TV_FOG_ENABLE_ASAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(TV_FOG_ENABLE_TSAN "Enable ThreadSanitizer (mutually exclusive with ASan)" OFF)

if(TV_FOG_ENABLE_ASAN AND TV_FOG_ENABLE_TSAN)
    message(FATAL_ERROR "TV_FOG_ENABLE_ASAN and TV_FOG_ENABLE_TSAN cannot both be ON")
endif()

find_package(Threads REQUIRED)

if(COMMAND traverse_verify_h3_pin)
    traverse_verify_h3_pin("map-fog-engine/fog-prep" 4)
endif()

add_library(traverse_fog_prep_obj OBJECT
    src/fog_core.cpp
    src/fog_log.cpp
)

        target_include_directories(traverse_fog_prep_obj
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(traverse_fog_prep_obj PRIVATE Threads::Threads)

if(COMMAND traverse_apply_unified_cpp_options)
    traverse_apply_unified_cpp_options(traverse_fog_prep_obj)
else()
    target_compile_features(traverse_fog_prep_obj PRIVATE cxx_std_20)
    set_target_properties(traverse_fog_prep_obj PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
        POSITION_INDEPENDENT_CODE ON
        CXX_VISIBILITY_PRESET hidden
        C_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
        target_compile_options(traverse_fog_prep_obj PRIVATE
            -fvisibility=hidden
            -fvisibility-inlines-hidden
            -fexceptions
            -frtti
            -Wall
            -Wextra
            -Wpedantic
        )
        if(NOT APPLE)
            target_compile_options(traverse_fog_prep_obj PRIVATE
                -ffunction-sections
                -fdata-sections
            )
        endif()
    endif()
endif()

if(NOT TRAVERSE_UNIFIED_BUILD AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
    if(TV_FOG_ENABLE_ASAN)
        target_compile_options(traverse_fog_prep_obj PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    elseif(TV_FOG_ENABLE_TSAN)
        target_compile_options(traverse_fog_prep_obj PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
    endif()
endif()

if(NOT TRAVERSE_UNIFIED_BUILD)
    add_library(traverse_fog_prep SHARED
        $<TARGET_OBJECTS:traverse_fog_prep_obj>
    )
    target_include_directories(traverse_fog_prep
        PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    target_link_libraries(traverse_fog_prep PRIVATE Threads::Threads)

    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
        if(TV_FOG_ENABLE_ASAN)
            target_link_options(traverse_fog_prep PRIVATE -fsanitize=address,undefined)
        elseif(TV_FOG_ENABLE_TSAN)
            target_link_options(traverse_fog_prep PRIVATE -fsanitize=thread)
        endif()
    endif()

    if(APPLE AND NOT TV_FOG_ENABLE_ASAN AND NOT TV_FOG_ENABLE_TSAN)
        set(APPLE_EXPORTS "${CMAKE_CURRENT_SOURCE_DIR}/exports/apple_exports.txt")
        target_link_options(traverse_fog_prep PRIVATE
            "-Wl,-exported_symbols_list,${APPLE_EXPORTS}"
            "-Wl,-dead_strip"
        )
        set_target_properties(traverse_fog_prep PROPERTIES
            LINK_DEPENDS "${APPLE_EXPORTS}"
        )
    elseif(UNIX AND NOT APPLE AND NOT TV_FOG_ENABLE_ASAN AND NOT TV_FOG_ENABLE_TSAN)
        set(ELF_EXPORTS "${CMAKE_CURRENT_SOURCE_DIR}/exports/elf_exports.map")
        target_link_options(traverse_fog_prep PRIVATE
            "-Wl,--version-script=${ELF_EXPORTS}"
            "-Wl,--gc-sections"
            "-Wl,-z,max-page-size=16384"
        )
        set_target_properties(traverse_fog_prep PROPERTIES
            LINK_DEPENDS "${ELF_EXPORTS}"
        )
    endif()

    if(TV_FOG_BUILD_TESTS)
        function(tv_fog_apply_sanitizers target_name)
            if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
                if(TV_FOG_ENABLE_ASAN)
                    target_compile_options(${target_name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
                    target_link_options(${target_name} PRIVATE -fsanitize=address,undefined)
                elseif(TV_FOG_ENABLE_TSAN)
                    target_compile_options(${target_name} PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
                    target_link_options(${target_name} PRIVATE -fsanitize=thread)
                endif()
            endif()
        endfunction()

        enable_testing()
        add_executable(fog_prep_smoke
            tests/fog_prep_smoke.cpp
        )
        target_link_libraries(fog_prep_smoke PRIVATE traverse_fog_prep Threads::Threads)
        target_compile_features(fog_prep_smoke PRIVATE cxx_std_20)
        tv_fog_apply_sanitizers(fog_prep_smoke)
        add_test(NAME fog_prep_smoke COMMAND fog_prep_smoke)

        add_executable(fog_prep_stress_test
            tests/fog_prep_stress_test.cpp
        )
        target_link_libraries(fog_prep_stress_test PRIVATE traverse_fog_prep Threads::Threads)
        target_compile_features(fog_prep_stress_test PRIVATE cxx_std_20)
        tv_fog_apply_sanitizers(fog_prep_stress_test)
        add_test(NAME fog_prep_stress_test COMMAND fog_prep_stress_test)

        add_executable(test_fog_log
            tests/test_fog_log.cpp
        )
        target_link_libraries(test_fog_log PRIVATE traverse_fog_prep Threads::Threads)
        target_compile_features(test_fog_log PRIVATE cxx_std_20)
        tv_fog_apply_sanitizers(test_fog_log)
        add_test(NAME test_fog_log COMMAND test_fog_log)

        add_executable(test_fog_log_macro
            tests/test_fog_log_macro.cpp
            $<TARGET_OBJECTS:traverse_fog_prep_obj>
        )
        target_include_directories(test_fog_log_macro PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
        )
        target_link_libraries(test_fog_log_macro PRIVATE Threads::Threads)
        target_compile_features(test_fog_log_macro PRIVATE cxx_std_20)
        tv_fog_apply_sanitizers(test_fog_log_macro)
        add_test(NAME test_fog_log_macro COMMAND test_fog_log_macro)
    endif()
endif()
