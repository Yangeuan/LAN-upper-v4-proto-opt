QT       += core gui network widgets concurrent

CONFIG   += c++14
CONFIG   -= console

TARGET = ScopeDemo
local_pcie {
    TARGET = ScopeLocal
    DEFINES += SCOPE_EDITION_LOCAL=1
}
TEMPLATE = app

DEFINES += QT_DEPRECATED_WARNINGS
win32: DEFINES += _WIN32_WINNT=0x0601 WINVER=0x0601

win32: LIBS += -lnetapi32 -lws2_32
win32: RC_FILE = app.rc

# 警告开满，便于暴露隐患；-Wno-unknown-pragmas 屏蔽 MSC 风格 warning 杂讯
gcc: QMAKE_CXXFLAGS += -Wall -Wextra -Wno-unknown-pragmas -finput-charset=UTF-8
gcc: QMAKE_CXXFLAGS_RELEASE += -O3 -fno-math-errno -fno-trapping-math
gcc: QMAKE_CFLAGS_RELEASE   += -O3 -fno-math-errno -fno-trapping-math
msvc: QMAKE_CXXFLAGS += /utf-8

INCLUDEPATH += \
    $$PWD/src \
    $$PWD/src/app \
    $$PWD/src/backend \
    $$PWD/src/local \
    $$PWD/src/network \
    $$PWD/src/core \
    $$PWD/src/storage \
    $$PWD/src/decode \
    $$PWD/src/ui

DEPENDPATH += $$INCLUDEPATH

# --- app: 应用入口、主窗口、工作台预设与线程池 ---
HEADERS += \
    src/app/MainWindow.h \
    src/app/workspace_preset_io.h \
    src/app/scope_thread_pools.h \
    src/app/test_report_exporter.h

SOURCES += \
    src/app/main.cpp \
    src/app/MainWindow.cpp \
    src/app/mainwindow_ui.cpp \
    src/app/mainwindow_replay_io.cpp \
    src/app/workspace_preset_io.cpp \
    src/app/scope_thread_pools.cpp \
    src/app/test_report_exporter.cpp

# --- backend: 采集后端抽象接口（统一双模：远程网络与本地 PCIe 共用） ---
HEADERS += \
    src/backend/scope_device_backend.h \
    src/backend/unified_device_backend.h

SOURCES += \
    src/backend/scope_device_backend.cpp \
    src/backend/unified_device_backend.cpp

# --- local: Windows / Linux 本机直连 PCIe 后端（高速 4 路 + 低速 32 路 + 本地 v2 录盘） ---
HEADERS += \
    src/local/local_v2_recorder.h \
    src/local/pcie_driver_loader.h \
    src/local/local_pcie_backend.h

SOURCES += \
    src/local/local_v2_recorder.cpp \
    src/local/pcie_driver_loader.cpp \
    src/local/local_pcie_backend.cpp

# --- network: 通信协议帧定义、发现、TCP/UDP 与采集/存储控制 ---
HEADERS += \
    src/network/frame_def.h \
    src/network/protocol.h \
    src/network/tcp_comm_manager.h \
    src/network/device_discovery.h \
    src/network/acquisition_controller.h \
    src/network/device_storage_controller.h

SOURCES += \
    src/network/protocol.cpp \
    src/network/tcp_comm_manager.cpp \
    src/network/device_discovery.cpp \
    src/network/acquisition_controller.cpp \
    src/network/device_storage_controller.cpp

# --- core: 波形数据模型、切片视图、环形缓冲、定标、DSP 与光标模型 ---
HEADERS += \
    src/core/waveformmodel.h \
    src/core/wave_data_view.h \
    src/core/ringbuffer.h \
    src/core/voltageconverter.h \
    src/core/scope_simd.h \
    src/core/eye_diagram_engine.h \
    src/core/scope_dsp.h \
    src/core/scope_cursor.h

SOURCES += \
    src/core/waveformmodel.cpp \
    src/core/wave_data_view.cpp \
    src/core/eye_diagram_engine.cpp \
    src/core/scope_dsp.cpp \
    src/core/scope_cursor.cpp

# --- storage: 文件与 SMB 记录解析、数据源与回放浏览器 ---
HEADERS += \
    src/storage/dataparser.h \
    src/storage/datasource.h \
    src/storage/http_range_record_client.h \
    src/storage/smb_record_reader.h \
    src/storage/tdms_writer.h \
    src/storage/tdms_reader.h \
    src/storage/record_list_model.h \
    src/storage/round_table_model.h \
    src/storage/record_replay_dialog.h

SOURCES += \
    src/storage/dataparser.cpp \
    src/storage/datasource.cpp \
    src/storage/http_range_record_client.cpp \
    src/storage/smb_record_reader.cpp \
    src/storage/tdms_writer.cpp \
    src/storage/tdms_reader.cpp \
    src/storage/record_list_model.cpp \
    src/storage/round_table_model.cpp \
    src/storage/record_replay_dialog.cpp

# --- decode: 串口/SPI 解码核心、调度控制器、协议停靠窗与结果对照表 ---
HEADERS += \
    src/decode/protocol_decode_store.h \
    src/decode/smb_protocol_engine.h \
    src/decode/serial_decoder.h \
    src/decode/spi_decoder.h \
    src/decode/bus_protocol_decoders.h \
    src/decode/protocol_decode_controller.h \
    src/decode/protocol_dock_widget.h \
    src/decode/protocol_panel.h \
    src/decode/protocol_error_monitor.h

SOURCES += \
    src/decode/protocol_decode_store.cpp \
    src/decode/smb_protocol_engine.cpp \
    src/decode/serial_decoder.cpp \
    src/decode/spi_decoder.cpp \
    src/decode/bus_protocol_decoders.cpp \
    src/decode/protocol_decode_controller.cpp \
    src/decode/protocol_dock_widget.cpp \
    src/decode/protocol_panel.cpp \
    src/decode/protocol_error_monitor.cpp

# --- ui: 波形画布、分屏容器、参数/通道/测量/FFT 面板、快捷栏、主题与图标 ---
HEADERS += \
    src/ui/waveformwidget.h \
    src/ui/plotarea.h \
    src/ui/parameterpanel.h \
    src/ui/channel_inspector.h \
    src/ui/connection_settings_dialog.h \
    src/ui/measure_panel.h \
    src/ui/eye_diagram_dock.h \
    src/ui/fft_panel.h \
    src/ui/scope_quick_bar.h \
    src/ui/dock_title_bar.h \
    src/ui/replay_timeline_bar.h \
    src/ui/round_density_strip.h \
    src/ui/continuity_check_dialog.h \
    src/ui/scope_theme.h \
    src/ui/scope_icons.h \
    src/ui/si_unit_input.h \
    src/ui/toast_notification.h \
    src/ui/channel_quick_popup.h

SOURCES += \
    src/ui/waveformwidget.cpp \
    src/ui/plotarea.cpp \
    src/ui/parameterpanel.cpp \
    src/ui/channel_inspector.cpp \
    src/ui/connection_settings_dialog.cpp \
    src/ui/measure_panel.cpp \
    src/ui/eye_diagram_dock.cpp \
    src/ui/fft_panel.cpp \
    src/ui/scope_quick_bar.cpp \
    src/ui/dock_title_bar.cpp \
    src/ui/replay_timeline_bar.cpp \
    src/ui/round_density_strip.cpp \
    src/ui/continuity_check_dialog.cpp \
    src/ui/scope_theme.cpp \
    src/ui/scope_icons.cpp \
    src/ui/si_unit_input.cpp \
    src/ui/toast_notification.cpp \
    src/ui/channel_quick_popup.cpp

DISTFILES += \
    CHANGES.md

RESOURCES += \
    ui_assets.qrc

# Standalone CTest entry point, included in qmake distributions only.
DISTFILES += tests/eye_diagram_test.cpp
