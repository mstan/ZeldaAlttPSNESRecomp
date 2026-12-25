cmake_minimum_required(VERSION 3.20)
project(ZeldaALttPSNESRecomp LANGUAGES C CXX)
set(SNESRECOMP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/snesrecomp" CACHE PATH "snesrecomp checkout")
set(RECOMP_UI_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/recomp-ui" CACHE PATH "recomp-ui checkout")
include("${SNESRECOMP_ROOT}/cmake/SnesGame.cmake")
snesrecomp_add_game(ZeldaALttPSNESRecomp TIER2
    SOURCES src/main.c src/zelda_00.c src/gen_stubs.c src/zelda_cpu_infra.c
        src/zelda_world.c src/zelda_rtl.c src/zelda_wide.c
        src/zelda_indoor_view.c src/zelda_fade.c src/zelda_spc_player.c
        src/mods/zelda_widescreen_plugin.c src/mods/zelda_msu1_plugin.c
        src/mods/zelda_world_plugin.c
    DEFINITIONS SMW_DISABLE_LM=1)
if(SNESRECOMP_ENGINE_PATH STREQUAL "lle")
    set_property(SOURCE src/zelda_rtl.c APPEND PROPERTY COMPILE_DEFINITIONS ZELDA_SCHEDULER_LLE=1)
else()
    set_property(SOURCE src/zelda_rtl.c APPEND PROPERTY COMPILE_DEFINITIONS ZELDA_SCHEDULER_LLE=0)
endif()
include(CTest)
# Small ROM-free correctness gates; opt into them with BUILD_TESTING.
if(BUILD_TESTING)
    enable_testing()
    add_executable(alttp_world_coordinates_test tests/world_coordinates_test.c)
    set_target_properties(alttp_world_coordinates_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_include_directories(alttp_world_coordinates_test PRIVATE src)
    target_compile_features(alttp_world_coordinates_test PRIVATE c_std_11)
    add_test(NAME alttp_world_coordinates COMMAND alttp_world_coordinates_test)
    add_executable(alttp_dungeon_graph_test tests/dungeon_graph_test.c)
    set_target_properties(alttp_dungeon_graph_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_include_directories(alttp_dungeon_graph_test PRIVATE src)
    target_compile_features(alttp_dungeon_graph_test PRIVATE c_std_11)
    add_test(NAME alttp_dungeon_graph COMMAND alttp_dungeon_graph_test)
    add_executable(alttp_world_terrain_test tests/world_terrain_test.c)
    set_target_properties(alttp_world_terrain_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_include_directories(alttp_world_terrain_test PRIVATE src)
    target_compile_features(alttp_world_terrain_test PRIVATE c_std_11)
    add_test(NAME alttp_world_terrain COMMAND alttp_world_terrain_test)
    add_executable(alttp_wide_transition_test tests/wide_transition_test.c src/zelda_wide.c)
    set_target_properties(alttp_wide_transition_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_include_directories(alttp_wide_transition_test PRIVATE src)
    target_compile_features(alttp_wide_transition_test PRIVATE c_std_11)
    add_test(NAME alttp_wide_transition COMMAND alttp_wide_transition_test)
    add_executable(alttp_indoor_view_test tests/indoor_view_test.c src/zelda_indoor_view.c)
    set_target_properties(alttp_indoor_view_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_include_directories(alttp_indoor_view_test PRIVATE src)
    target_compile_features(alttp_indoor_view_test PRIVATE c_std_11)
    add_test(NAME alttp_indoor_view COMMAND alttp_indoor_view_test)
    add_executable(alttp_scene_fade_test tests/scene_fade_test.c src/zelda_fade.c)
    set_target_properties(alttp_scene_fade_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tests")
    target_include_directories(alttp_scene_fade_test PRIVATE src)
    target_compile_features(alttp_scene_fade_test PRIVATE c_std_11)
    add_test(NAME alttp_scene_fade COMMAND alttp_scene_fade_test)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME alttp_world_generated_hooks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_world_overrides.py")
endif()
