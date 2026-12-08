find_package(Threads REQUIRED)

add_executable(map_fog_demo
    main.cpp
)

target_link_libraries(map_fog_demo PRIVATE traverse_fog_prep Threads::Threads)
target_compile_features(map_fog_demo PRIVATE cxx_std_20)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
    if(TV_FOG_ENABLE_ASAN)
        target_compile_options(map_fog_demo PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(map_fog_demo PRIVATE -fsanitize=address,undefined)
    elseif(TV_FOG_ENABLE_TSAN)
        target_compile_options(map_fog_demo PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(map_fog_demo PRIVATE -fsanitize=thread)
    endif()
endif()

add_test(
    NAME map_fog_demo_smoke
    COMMAND map_fog_demo "${CMAKE_SOURCE_DIR}/fixtures/synthetic_viewport_cells.json"
)
