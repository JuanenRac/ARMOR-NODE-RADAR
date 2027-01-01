# ARMOR-NODE-RADAR host tests: the hardware-independent core, built with any C++17 compiler.
# Copyright (C) 2026 JuanenRac (Electro Hobby 3D). GPL-3.0-or-later.
cmake_minimum_required(VERSION 3.16)
project(armor_radar_host_tests CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_options(-Wall -Wextra -Wpedantic -Werror)

add_executable(test_core test_core.cpp)
add_executable(test_assisted_calibration test_assisted_calibration.cpp)
add_executable(test_frame_capture test_frame_capture.cpp)
add_executable(test_node test_node.cpp)
add_executable(test_sensitive_lock test_sensitive_lock.cpp)
add_executable(test_release test_release.cpp)
add_executable(test_mqtt_tls test_mqtt_tls.cpp)
add_executable(test_sensors test_sensors.cpp)
add_executable(test_cover_gaps test_cover_gaps.cpp)
add_executable(test_logic test_logic.cpp)
add_executable(test_family test_family.cpp)
add_executable(test_perimeter test_perimeter.cpp)
add_executable(test_uart_wake test_uart_wake.cpp)
# the s3-wifi board profile (an ESP32-S3-WROOM-1 N16R8 with no Ethernet): the same core headers compiled for the other board
add_executable(test_board_wifi test_board_wifi.cpp)
target_compile_definitions(test_board_wifi PRIVATE ARMOR_BOARD_S3_WIFI=1)
add_executable(emit_samples emit_samples.cpp)

# rules shared with the other nodes (ARMOR-COMMON/firmware_base/tests)
add_executable(test_base test_base.cpp)
add_executable(test_shared test_shared.cpp)
add_executable(test_shared_more test_shared_more.cpp)
add_executable(test_control test_control.cpp)
add_executable(test_update_confirm test_update_confirm.cpp)
add_executable(test_wire test_wire.cpp)
add_executable(test_wire_full test_wire_full.cpp)
add_executable(test_link_watch test_link_watch.cpp)
add_executable(test_fuzz_link test_fuzz_link.cpp)
add_executable(test_fuzz_sensor_frames test_fuzz_sensor_frames.cpp)
add_executable(test_log_line test_log_line.cpp)
add_executable(test_store_check test_store_check.cpp)
# the heartbeat of the tasks that carry the node's work: when one counts as stuck and what excuses it
add_executable(test_task_beat test_task_beat.cpp)
# how long a web request may take to bring its body, and reading away what a refused request left
add_executable(test_body_guard test_body_guard.cpp)
add_executable(test_diag test_diag.cpp)
# the exact limits and the failures of the jam rule, the pet filter, the offline ring and the radar health
add_executable(test_limits test_limits.cpp)

add_executable(test_image_board test_image_board.cpp)
add_executable(test_image_board_alt test_image_board.cpp)
target_compile_definitions(test_image_board_alt PRIVATE ARMOR_BOARD_S3_ETH=1)

enable_testing()
add_test(NAME core COMMAND test_core)
add_test(NAME assisted_calibration COMMAND test_assisted_calibration)
add_test(NAME frame_capture COMMAND test_frame_capture)
add_test(NAME node COMMAND test_node)
add_test(NAME sensitive_lock COMMAND test_sensitive_lock)
add_test(NAME release COMMAND test_release)
add_test(NAME link_watch COMMAND test_link_watch)
add_test(NAME fuzz_link COMMAND test_fuzz_link)
add_test(NAME fuzz_sensor_frames COMMAND test_fuzz_sensor_frames)
add_test(NAME log_line COMMAND test_log_line)
add_test(NAME store_check COMMAND test_store_check)
add_test(NAME task_beat COMMAND test_task_beat)
add_test(NAME body_guard COMMAND test_body_guard)
add_test(NAME mqtt_tls COMMAND test_mqtt_tls)
add_test(NAME sensors COMMAND test_sensors)
add_test(NAME cover_gaps COMMAND test_cover_gaps)
add_test(NAME logic COMMAND test_logic)
add_test(NAME family COMMAND test_family)
add_test(NAME perimeter COMMAND test_perimeter)
add_test(NAME uart_wake COMMAND test_uart_wake)
add_test(NAME board_wifi COMMAND test_board_wifi)
add_test(NAME base COMMAND test_base)
add_test(NAME shared COMMAND test_shared)
add_test(NAME shared_more COMMAND test_shared_more)
add_test(NAME control COMMAND test_control ${CMAKE_CURRENT_SOURCE_DIR}/../../ARMOR-COMMON/conformance)
add_test(NAME update_confirm COMMAND test_update_confirm)
add_test(NAME wire COMMAND test_wire ${CMAKE_CURRENT_SOURCE_DIR}/../../ARMOR-COMMON/conformance/wire_cases.tsv)
add_test(NAME wire_full COMMAND test_wire_full ${CMAKE_CURRENT_SOURCE_DIR}/../../ARMOR-COMMON/conformance/wire_full_cases.tsv)
add_test(NAME diag COMMAND test_diag)
add_test(NAME limits COMMAND test_limits)
add_test(NAME image_board COMMAND test_image_board)
add_test(NAME image_board_alt COMMAND test_image_board_alt)

# the panel's texts: eight languages in every row and a text for every error the firmware can answer with
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME panel_text COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_panel_text.py)
  # no task keeps a big copy of the settings on its small stack, every task has the stack its job needs, GitHub's long redirects fit the HTTP buffer
  add_test(NAME task_safety COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_task_safety.py)
  # a saved time zone applies at once; the panel can still say that a restart is needed
  add_test(NAME save_paths COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_save_paths.py)
  # the Bluetooth set-up keeps the session of the phone under its lock, and a request or an answer never crosses to another connection
  add_test(NAME ble_session COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_ble_session.py)
  # the firmware upload reads the board mark, refuses an image of another board before the boot slot is set, and the switch looks at the other slot
  add_test(NAME ota_board COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_ota_board.py)
  # the routes every node of the family serves, the routes the panel calls, and the stand-in node the panel is tried against
  add_test(NAME routes COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_routes.py)
  # the PC side of the transparent serial bridge, against a node made up for the test
  add_test(NAME bridge_client COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_bridge_client.py)
  # a USB flash without erase leaves the settings store of the node as it is
  add_test(NAME split_image COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_split_image.py)
  # a storage or network step that fails is said and survived, never an abort and restart loop
  add_test(NAME boot_survives COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_boot_survives.py)
  # the partition sizes of the READMEs and claims that had fallen behind
  add_test(NAME documents COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_docs.py)
  # the timer task never waits for the pins' lock: the end of a pulse is only marked there and applied by the polling task
  add_test(NAME gpio_timer COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_gpio_timer.py)
endif()

# the sign-in and set-up screens run in a made-up browser: nothing typed is lost when the language changes (skipped without Node.js)
find_program(NODE_PROGRAM node)
if(NODE_PROGRAM)
  add_test(NAME login_panel COMMAND ${NODE_PROGRAM} ${CMAKE_CURRENT_SOURCE_DIR}/check_login_panel.mjs)
endif()
