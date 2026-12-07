cmake_minimum_required(VERSION 3.22)

project(TraVerseMapFogEngine
    VERSION 0.2.0
    DESCRIPTION "Autonomous MapLibre + Fog of War rendering SDK (B1-split)"
    LANGUAGES C CXX
)

option(TRAVERSE_UNIFIED_BUILD "Build fog-prep as OBJECT library for unified host linking" OFF)
option(TV_MAP_FOG_BUILD_DEMO "Build standalone demo smoke application" ON)

add_subdirectory(fog-prep)

if(NOT TRAVERSE_UNIFIED_BUILD AND TV_MAP_FOG_BUILD_DEMO)
    enable_testing()
    add_subdirectory(examples/demo-app)
    if(NOT ANDROID)
        add_subdirectory(android/src/main/cpp)
    endif()
endif()
