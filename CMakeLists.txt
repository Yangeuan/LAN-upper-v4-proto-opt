cmake_minimum_required(VERSION 3.16)

project(WDScopeDesktop VERSION 4.0.0 LANGUAGES CXX)

option(SCOPE_BUILD_NETWORK "Build network edition executable (ScopeNetwork)" ON)
option(SCOPE_BUILD_LOCAL   "Build local PCIe edition executable (ScopeLocal)" ON)
option(SCOPE_BUILD_TESTS   "Build automated unit test targets" ON)
set(SCOPE_QT_MAJOR "" CACHE STRING "Optional Qt major version override (5 or 6; empty = auto)")

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

if(SCOPE_QT_MAJOR STREQUAL "5")
    find_package(Qt5 5.14 REQUIRED COMPONENTS Core Gui Widgets Network Concurrent)
    set(QT_VERSION_MAJOR 5)
elseif(SCOPE_QT_MAJOR STREQUAL "6")
    find_package(Qt6 6.2 REQUIRED COMPONENTS Core Gui Widgets Network Concurrent)
    set(QT_VERSION_MAJOR 6)
else()
    find_package(QT NAMES Qt5 Qt6 REQUIRED COMPONENTS Core Gui Widgets Network Concurrent)
    find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Core Gui Widgets Network Concurrent)
endif()

if(QT_VERSION_MAJOR GREATER_EQUAL 6)
    set(CMAKE_CXX_STANDARD 17)
else()
    set(CMAKE_CXX_STANDARD 14)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

message(STATUS "WDScopeDesktop: Qt${QT_VERSION_MAJOR} (${CMAKE_CXX_COMPILER_ID}) on ${CMAKE_SYSTEM_NAME} (${CMAKE_SYSTEM_PROCESSOR})")

set(SCOPE_CORE_SOURCES
    # --- app (shared MainWindow, UI, replay IO, presets, thread pools) ---
    src/app/MainWindow.h
    src/app/MainWindow.cpp
    src/app/mainwindow_ui.cpp
    src/app/mainwindow_replay_io.cpp
    src/app/workspace_preset_io.h
    src/app/workspace_preset_io.cpp
    src/app/scope_thread_pools.h
    src/app/scope_thread_pools.cpp
    src/app/test_report_exporter.h
    src/app/test_report_exporter.cpp

    # --- backend ---
    src/backend/scope_device_backend.h
    src/backend/scope_device_backend.cpp
    src/backend/unified_device_backend.h
    src/backend/unified_device_backend.cpp

    # --- local (Win / Linux dual-board PCIe + local v2 recorder) ---
    src/local/local_v2_recorder.h
    src/local/local_v2_recorder.cpp
    src/local/pcie_driver_loader.h
    src/local/pcie_driver_loader.cpp
    src/local/local_pcie_backend.h
    src/local/local_pcie_backend.cpp

    # --- network ---
    src/network/frame_def.h
    src/network/protocol.h
    src/network/protocol.cpp
    src/network/tcp_comm_manager.h
    src/network/tcp_comm_manager.cpp
    src/network/device_discovery.h
    src/network/device_discovery.cpp
    src/network/acquisition_controller.h
    src/network/acquisition_controller.cpp
    src/network/device_storage_controller.h
    src/network/device_storage_controller.cpp

    # --- core ---
    src/core/waveformmodel.h
    src/core/waveformmodel.cpp
    src/core/wave_data_view.h
    src/core/wave_data_view.cpp
    src/core/ringbuffer.h
    src/core/voltageconverter.h
    src/core/scope_simd.h
    src/core/eye_diagram_engine.h
    src/core/scope_dsp.h
    src/core/eye_diagram_engine.cpp
    src/core/scope_dsp.cpp
    src/core/scope_cursor.h
    src/core/scope_cursor.cpp

    # --- storage ---
    src/storage/dataparser.h
    src/storage/dataparser.cpp
    src/storage/datasource.h
    src/storage/datasource.cpp
    src/storage/http_range_record_client.h
    src/storage/smb_record_reader.h
    src/storage/http_range_record_client.cpp
    src/storage/smb_record_reader.cpp
    src/storage/tdms_writer.h
    src/storage/tdms_writer.cpp
    src/storage/tdms_reader.h
    src/storage/tdms_reader.cpp
    src/storage/record_list_model.h
    src/storage/record_list_model.cpp
    src/storage/round_table_model.h
    src/storage/round_table_model.cpp
    src/storage/record_replay_dialog.h
    src/storage/record_replay_dialog.cpp

    # --- decode ---
    src/decode/protocol_decode_store.h
    src/decode/protocol_decode_store.cpp
    src/decode/smb_protocol_engine.h
    src/decode/smb_protocol_engine.cpp
    src/decode/serial_decoder.h
    src/decode/serial_decoder.cpp
    src/decode/spi_decoder.h
    src/decode/spi_decoder.cpp
    src/decode/bus_protocol_decoders.h
    src/decode/bus_protocol_decoders.cpp
    src/decode/protocol_decode_controller.h
    src/decode/protocol_decode_controller.cpp
    src/decode/protocol_dock_widget.h
    src/decode/protocol_dock_widget.cpp
    src/decode/protocol_panel.h
    src/decode/protocol_panel.cpp
    src/decode/protocol_error_monitor.h
    src/decode/protocol_error_monitor.cpp

    # --- ui ---
    src/ui/waveformwidget.h
    src/ui/waveformwidget.cpp
    src/ui/plotarea.h
    src/ui/plotarea.cpp
    src/ui/parameterpanel.h
    src/ui/parameterpanel.cpp
    src/ui/channel_inspector.h
    src/ui/channel_inspector.cpp
    src/ui/connection_settings_dialog.h
    src/ui/connection_settings_dialog.cpp
    src/ui/measure_panel.h
    src/ui/measure_panel.cpp
    src/ui/eye_diagram_dock.h
    src/ui/fft_panel.h
    src/ui/eye_diagram_dock.cpp
    src/ui/fft_panel.cpp
    src/ui/scope_quick_bar.h
    src/ui/scope_quick_bar.cpp
    src/ui/dock_title_bar.h
    src/ui/dock_title_bar.cpp
    src/ui/replay_timeline_bar.h
    src/ui/replay_timeline_bar.cpp
    src/ui/round_density_strip.h
    src/ui/round_density_strip.cpp
    src/ui/continuity_check_dialog.h
    src/ui/continuity_check_dialog.cpp
    src/ui/scope_theme.h
    src/ui/scope_theme.cpp
    src/ui/scope_icons.h
    src/ui/scope_icons.cpp
    src/ui/si_unit_input.h
    src/ui/si_unit_input.cpp
    src/ui/toast_notification.h
    src/ui/toast_notification.cpp
    src/ui/channel_quick_popup.h
    src/ui/channel_quick_popup.cpp

    # --- Qt resources ---
    ui_assets.qrc
)

add_library(scope_core STATIC ${SCOPE_CORE_SOURCES})

target_include_directories(scope_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app
    ${CMAKE_CURRENT_SOURCE_DIR}/src/backend
    ${CMAKE_CURRENT_SOURCE_DIR}/src/local
    ${CMAKE_CURRENT_SOURCE_DIR}/src/network
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/storage
    ${CMAKE_CURRENT_SOURCE_DIR}/src/decode
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
)

target_link_libraries(scope_core PUBLIC
    Qt${QT_VERSION_MAJOR}::Core
    Qt${QT_VERSION_MAJOR}::Gui
    Qt${QT_VERSION_MAJOR}::Widgets
    Qt${QT_VERSION_MAJOR}::Network
    Qt${QT_VERSION_MAJOR}::Concurrent
)

target_compile_definitions(scope_core PUBLIC QT_DEPRECATED_WARNINGS)

if(WIN32)
    target_compile_definitions(scope_core PUBLIC _WIN32_WINNT=0x0601 WINVER=0x0601)
    target_link_libraries(scope_core PUBLIC netapi32 ws2_32)
elseif(UNIX AND NOT APPLE)
    find_package(Threads REQUIRED)
    target_link_libraries(scope_core PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(scope_core PUBLIC
        -Wall -Wextra -Wno-unknown-pragmas -finput-charset=UTF-8
        $<$<CONFIG:Release>:-O3 -fno-math-errno -fno-trapping-math>
    )
elseif(MSVC)
    target_compile_options(scope_core PUBLIC /utf-8 /W3)
endif()

set(SCOPE_WIN_RC "")
if(WIN32)
    set(SCOPE_WIN_RC app.rc)
endif()

# ============================================================================
# 主线产物 1：网络版（ScopeNetwork）
# ============================================================================
if(SCOPE_BUILD_NETWORK)
    add_executable(ScopeNetwork WIN32
        src/app/main.cpp
        ${SCOPE_WIN_RC}
    )
    target_compile_definitions(ScopeNetwork PRIVATE SCOPE_EDITION_NETWORK=1)
    target_link_libraries(ScopeNetwork PRIVATE scope_core)
endif()

# ============================================================================
# 三线产物 2：本地直连版（ScopeLocal，跨 Windows / Linux，自动探测高速 4 路与低速 32 路）
# ============================================================================
if(SCOPE_BUILD_LOCAL)
    add_executable(ScopeLocal WIN32
        src/app/main.cpp
        ${SCOPE_WIN_RC}
    )
    target_compile_definitions(ScopeLocal PRIVATE SCOPE_EDITION_LOCAL=1)
    target_link_libraries(ScopeLocal PRIVATE scope_core)
endif()

# ============================================================================
# 自动化单元测试（ctest）
# ============================================================================
if(SCOPE_BUILD_TESTS)
    enable_testing()

    add_executable(eye_diagram_test tests/eye_diagram_test.cpp)
    target_link_libraries(eye_diagram_test PRIVATE scope_core)
    add_test(NAME eye_diagram_test COMMAND eye_diagram_test "${SCOPE_TEST_DATA_DIR}/v2_wd7104_sample")

    add_executable(local_pcie_backend_test tests/local_pcie_backend_test.cpp)
    target_link_libraries(local_pcie_backend_test PRIVATE scope_core)
    add_test(NAME local_pcie_backend_test COMMAND local_pcie_backend_test)

    add_executable(wd7104_dual_board_test tests/wd7104_dual_board_test.cpp)
    target_link_libraries(wd7104_dual_board_test PRIVATE scope_core)
    set(SCOPE_TEST_DATA_DIR "" CACHE PATH "Optional fixture dir containing v2_wd7104_sample for wd7104_dual_board_test")
    if(SCOPE_TEST_DATA_DIR AND EXISTS "${SCOPE_TEST_DATA_DIR}/v2_wd7104_sample")
        add_test(NAME wd7104_dual_board_test
            COMMAND wd7104_dual_board_test "${SCOPE_TEST_DATA_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/wd7104_test_out")
    endif()

    add_executable(protocol_engine_test tests/protocol_engine_test.cpp)
    target_link_libraries(protocol_engine_test PRIVATE scope_core)
    if(WIN32)
        target_link_libraries(protocol_engine_test PRIVATE psapi)
    endif()
    add_test(NAME protocol_engine_test COMMAND protocol_engine_test)

    add_executable(bus_decoders_test tests/bus_decoders_test.cpp)
    target_link_libraries(bus_decoders_test PRIVATE scope_core)
    add_test(NAME bus_decoders_test COMMAND bus_decoders_test)

    add_executable(tdms_writer_test tests/tdms_writer_test.cpp)
    target_link_libraries(tdms_writer_test PRIVATE scope_core)
    add_test(NAME tdms_writer_test COMMAND tdms_writer_test "${CMAKE_CURRENT_BINARY_DIR}/tdms_test_out")
endif()
