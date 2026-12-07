find_package(Threads REQUIRED)

add_executable(map_fog_demo
    main.cpp
)

target_link_libraries(map_fog_demo PRIVATE traverse_fog_prep Threads::Threads)
target_compile_features(map_fog_demo PRIVATE cxx_std_20)

add_test(
    NAME map_fog_demo_smoke
    COMMAND map_fog_demo "${CMAKE_SOURCE_DIR}/fixtures/synthetic_viewport_cells.json"
)
