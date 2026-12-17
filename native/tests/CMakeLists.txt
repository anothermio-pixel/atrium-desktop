include(FetchContent)
set(_atrium_gtest_init_url "https://github.com/google/googletest/archive/refs/tags/v1.18.0.zip")
if(DEFINED ENV{ATRIUM_GTEST_URL} AND NOT "$ENV{ATRIUM_GTEST_URL}" STREQUAL "")
    set(_atrium_gtest_init_url "$ENV{ATRIUM_GTEST_URL}")
endif()
set(ATRIUM_GTEST_URL "${_atrium_gtest_init_url}" CACHE STRING "GoogleTest archive URL")
string(REPLACE "\\" "/" _atrium_gtest_url "${ATRIUM_GTEST_URL}")
set(gtest_force_shared_crt OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_Declare(googletest
    URL "${_atrium_gtest_url}"
    URL_HASH SHA256=63b9c77751a5b8f492486005f67533fdc58682b67476fcb91650be5958d5195a
    SYSTEM
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(googletest)

add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/W4;/WX;/permissive-;/utf-8;/DUNICODE;/D_UNICODE>")

include(GoogleTest)
add_executable(atrium_unit_tests
    gtest_mta_env.cpp
    app_catalog_rules.cpp
    bar_edge.cpp
    bar_shutdown.cpp
    capture_policy.cpp
    desktop_backdrop_target.cpp
    desktop_icons.cpp
    desktop_shelf.cpp
    folder_stack_layout.cpp
    folder_stacks.cpp
    game_pause.cpp
    genie_mesh.cpp
    genie_minimize.cpp
    genie_quad.cpp
    glass_present_retry.cpp
    hibernate_status.cpp
    hover_wave.cpp
    ime_status.cpp
    launchpad_categories.cpp
    launchpad_model.cpp
    list_scroll.cpp
    media_model.cpp
    menu_bar_interaction.cpp
    messengers.cpp
    monitor_brightness.cpp
    music_bars.cpp
    near_hover.cpp
    network_monitor.cpp
    open_settings_queue.cpp
    panel_capture_crop.cpp
    parsers.cpp
    persistence_recovery.cpp
    power_card_hit.cpp
    quick_toggles.cpp
    quiet_profile.cpp
    search_query_tests.cpp
    shell_launch.cpp
    shell_taskbar.cpp
    file_search_tests.cpp
    stage_displays.cpp
    stage_excluded.cpp
    stage_scroll.cpp
    stage_watch.cpp
    start_menu_sort.cpp
    system_search.cpp
    system_search_identity.cpp
    system_settings_parser.cpp
    taskbar_audio.cpp
    tray_click.cpp
    tray_host_exit.cpp
    tray_interaction.cpp
    tray_match.cpp
    touch_gestures.cpp
    widget_layout.cpp
    quick_answer.cpp
    tray_protocol.cpp
    remote_host.cpp
    weather.cpp
    widget_refresh.cpp
    win_key.cpp
    win32_path.cpp
    window_snapshot.cpp)
target_link_libraries(atrium_unit_tests PRIVATE atrium_core_lib GTest::gtest_main)
add_dependencies(atrium_unit_tests atrium_indexer)
gtest_discover_tests(atrium_unit_tests
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS "unit" TIMEOUT 30)

add_executable(atrium_render_tests
    render/render_test_env.cpp
    render/glass_render_tests.cpp
    render/genie_render_tests.cpp
    render/bar_painter_render_tests.cpp)
target_link_libraries(atrium_render_tests PRIVATE atrium_core_lib GTest::gtest_main)
set(render_test_fonts MiSans-Medium.otf MiSans-Demibold.otf MiSans-Semibold.otf)
list(TRANSFORM render_test_fonts PREPEND ${PROJECT_SOURCE_DIR}/../assets/fonts/)
add_custom_command(TARGET atrium_render_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:atrium_render_tests>/Fonts
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${render_test_fonts} $<TARGET_FILE_DIR:atrium_render_tests>/Fonts)
gtest_discover_tests(atrium_render_tests
    DISCOVERY_MODE PRE_TEST
    TEST_LIST atrium_render_tests_LIST
    EXTRA_ARGS --development --data-dir "${CMAKE_CURRENT_BINARY_DIR}/test_data/render"
    PROPERTIES LABELS "render" TIMEOUT 60)

# Read-only probe of this machine's Windows settings and tools catalog (not run by ctest).
add_executable(system_search_probe system_search_probe.cpp)
target_link_libraries(system_search_probe PRIVATE atrium_core_lib)

# Opt-in real Core Audio probe (not run by ctest); creates only silent sessions owned by the probe.
add_executable(taskbar_audio_probe taskbar_audio_probe.cpp)
target_link_libraries(taskbar_audio_probe PRIVATE atrium_core_lib)

add_executable(display_settings_tests display_settings.cpp)
target_link_libraries(display_settings_tests PRIVATE atrium_core_lib GTest::gtest)
gtest_discover_tests(display_settings_tests
    DISCOVERY_MODE PRE_TEST
    TEST_LIST display_settings_tests_LIST
    EXTRA_ARGS --development
    PROPERTIES LABELS "unit" TIMEOUT 30)

add_executable(app_processes_tests app_processes.cpp)
target_link_libraries(app_processes_tests PRIVATE atrium_core_lib GTest::gtest)
gtest_discover_tests(app_processes_tests
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS "unit" TIMEOUT 20 RESOURCE_LOCK app_processes)

add_executable(usb_volume_tests usb_volume.cpp)
target_link_libraries(usb_volume_tests PRIVATE atrium_core_lib GTest::gtest)
gtest_discover_tests(usb_volume_tests
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS "unit" TIMEOUT 20)

# The bubble's model is pure: no window, no device. The check builds only it
# and the test, so it runs anywhere.
add_executable(ime_bubble_tests ime_bubble.cpp ../core/ui/ime_bubble_model.cpp)
target_include_directories(ime_bubble_tests PRIVATE ../core)
target_compile_definitions(ime_bubble_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(ime_bubble_tests PRIVATE GTest::gtest_main)
gtest_discover_tests(ime_bubble_tests
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS "unit" TIMEOUT 20)

add_executable(ime_glyph_tests ime_glyph.cpp)
target_link_libraries(ime_glyph_tests PRIVATE atrium_core_lib GTest::gtest)
gtest_discover_tests(ime_glyph_tests
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS "unit" TIMEOUT 20)

add_executable(localization_tests gtest_mta_env.cpp localization_checks.cpp)
target_link_libraries(localization_tests PRIVATE atrium_core_lib GTest::gtest_main)
add_custom_command(TARGET localization_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${PROJECT_SOURCE_DIR}/../locales" "$<TARGET_FILE_DIR:localization_tests>/locales"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${PROJECT_SOURCE_DIR}/../tests/fixtures/locales" "$<TARGET_FILE_DIR:localization_tests>/locales")
gtest_discover_tests(localization_tests
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS "unit" TIMEOUT 20)

add_executable(icon_cache_tests icon_cache_tests.cpp)
target_link_libraries(icon_cache_tests PRIVATE atrium_core_lib GTest::gtest)
gtest_discover_tests(icon_cache_tests
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS "unit" TIMEOUT 20)

add_executable(panel_fixes_tests gtest_mta_env.cpp panel_fixes.cpp)
target_link_libraries(panel_fixes_tests PRIVATE atrium_core_lib GTest::gtest_main)
gtest_discover_tests(panel_fixes_tests
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS "integration" TIMEOUT 30 RESOURCE_LOCK desktop_shell)

add_executable(desktop_widgets_lifecycle_tests desktop_widgets_lifecycle.cpp)
target_link_libraries(desktop_widgets_lifecycle_tests PRIVATE atrium_core_lib GTest::gtest_main)
gtest_discover_tests(desktop_widgets_lifecycle_tests
    DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --development --data-dir "${CMAKE_CURRENT_BINARY_DIR}/test_data/desktop_widgets_lifecycle"
    PROPERTIES LABELS "integration" TIMEOUT 30 RESOURCE_LOCK desktop_shell)

add_executable(core_exit_tests gtest_mta_env.cpp core_exit.cpp)
target_link_libraries(core_exit_tests PRIVATE atrium_core_lib GTest::gtest_main)
gtest_discover_tests(core_exit_tests
    DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --development --data-dir "${CMAKE_CURRENT_BINARY_DIR}/test_data/core_exit"
    PROPERTIES LABELS "unit" TIMEOUT 15)

add_executable(crash_dump_tests gtest_mta_env.cpp crash_dump.cpp)
target_link_libraries(crash_dump_tests PRIVATE atrium_core_lib GTest::gtest_main)
gtest_discover_tests(crash_dump_tests
    DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --development --data-dir "${CMAKE_CURRENT_BINARY_DIR}/crash_dump_test_data"
    PROPERTIES LABELS "unit" TIMEOUT 30)

add_executable(settings_server_tests gtest_mta_env.cpp settings_server.cpp)
target_link_libraries(settings_server_tests PRIVATE atrium_core_lib GTest::gtest_main)
gtest_discover_tests(settings_server_tests
    DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --development --data-dir "${CMAKE_CURRENT_BINARY_DIR}/test_data/settings_server"
    PROPERTIES LABELS "integration" TIMEOUT 20)

add_executable(privilege_lifecycle_tests gtest_mta_env.cpp privilege_lifecycle.cpp)
target_link_libraries(privilege_lifecycle_tests PRIVATE atrium_core_lib GTest::gtest_main)
gtest_discover_tests(privilege_lifecycle_tests
    DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --development --data-dir "${CMAKE_CURRENT_BINARY_DIR}/test_data/privilege_lifecycle"
    PROPERTIES LABELS "integration" TIMEOUT 20)

add_executable(desktop_agent_tests gtest_mta_env.cpp desktop_agent.cpp)
target_link_libraries(desktop_agent_tests PRIVATE atrium_core_lib GTest::gtest_main)
gtest_discover_tests(desktop_agent_tests
    DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --development --data-dir "${CMAKE_CURRENT_BINARY_DIR}/test_data/desktop_agent"
    PROPERTIES LABELS "integration" TIMEOUT 30 RESOURCE_LOCK desktop_shell)

add_executable(desktop_agent_e2e_tests desktop_agent_e2e.cpp)
target_link_libraries(desktop_agent_e2e_tests PRIVATE atrium_core_lib GTest::gtest)
gtest_discover_tests(desktop_agent_e2e_tests
    DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --development --data-dir "${CMAKE_CURRENT_BINARY_DIR}/test_data/desktop_agent_e2e"
    PROPERTIES LABELS "integration" TIMEOUT 30 RESOURCE_LOCK desktop_shell)

add_executable(desktop_agent_races_tests desktop_agent_races.cpp)
target_link_libraries(desktop_agent_races_tests PRIVATE atrium_core_lib GTest::gtest)
gtest_discover_tests(desktop_agent_races_tests
    DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --development --data-dir "${CMAKE_CURRENT_BINARY_DIR}/test_data/desktop_agent_races"
    PROPERTIES LABELS "integration" TIMEOUT 25 RESOURCE_LOCK desktop_shell)

add_executable(desktop_agent_pipe_tests gtest_mta_env.cpp desktop_agent_pipe.cpp)
target_link_libraries(desktop_agent_pipe_tests PRIVATE atrium_core_lib GTest::gtest_main)
gtest_discover_tests(desktop_agent_pipe_tests
    DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --development --data-dir "${CMAKE_CURRENT_BINARY_DIR}/test_data/desktop_agent_pipe"
    PROPERTIES LABELS "integration" TIMEOUT 30 RESOURCE_LOCK desktop_shell)

add_executable(desktop_agent_sched_tests gtest_mta_env.cpp desktop_agent_sched.cpp)
target_link_libraries(desktop_agent_sched_tests PRIVATE atrium_core_lib GTest::gtest_main)
gtest_discover_tests(desktop_agent_sched_tests
    DISCOVERY_MODE PRE_TEST
    EXTRA_ARGS --development --data-dir "${CMAKE_CURRENT_BINARY_DIR}/test_data/desktop_agent_sched"
    PROPERTIES LABELS "integration" TIMEOUT 30 RESOURCE_LOCK desktop_shell)

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/atrium_extra_labels.cmake"
    "if(atrium_render_tests_LIST)\n"
    "    set_tests_properties(\${atrium_render_tests_LIST} PROPERTIES LABELS \"render;warp\")\n"
    "endif()\n"
    "if(display_settings_tests_LIST)\n"
    "    set_tests_properties(\${display_settings_tests_LIST} PROPERTIES LABELS \"unit;settings\")\n"
    "endif()\n")
set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES "${CMAKE_CURRENT_BINARY_DIR}/atrium_extra_labels.cmake")

# Manual, read-only by default. Explicit --click uses the actual TrayModel worker.
add_executable(tray_notify_probe tray_notify_probe.cpp)
target_link_libraries(tray_notify_probe PRIVATE atrium_core_lib)

add_executable(tray_live_probe tray_live_probe.cpp)
target_link_libraries(tray_live_probe PRIVATE atrium_core_lib)

# Puts a tray host in front of Explorer's for a few seconds: run by hand, with Atrium's host off.
add_executable(tray_host_probe tray_host_probe.cpp)
target_link_libraries(tray_host_probe PRIVATE atrium_core_lib)

add_executable(atrium_index_tests
    index_store_query_tests.cpp
    index_ntfs_tests.cpp
    index_cache_walker_tests.cpp
    index_protocol_pipe_tests.cpp)
target_link_libraries(atrium_index_tests PRIVATE atrium_index GTest::gtest_main)
add_dependencies(atrium_index_tests atrium_indexer)
gtest_discover_tests(atrium_index_tests
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS "unit" TIMEOUT 120)

# Read-only NTFS MFT indexing and query latency benchmark (not run by ctest).
add_executable(atrium_index_bench index_bench.cpp)
target_link_libraries(atrium_index_bench PRIVATE atrium_index psapi)
