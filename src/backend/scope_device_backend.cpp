#include "scope_device_backend.h"

#include <chrono>

ScopeDeviceBackend::ScopeDeviceBackend(QObject *parent)
    : QObject(parent)
{
    qRegisterMetaType<ScopeDeviceBackend::ConnState>("ScopeDeviceBackend::ConnState");
    qRegisterMetaType<board_caps_t>("board_caps_t");
    qRegisterMetaType<active_cfg_resp_t>("active_cfg_resp_t");
    qRegisterMetaType<host_telemetry_t>("host_telemetry_t");
}

qint64 ScopeDeviceBackend::currentUtcEpochNs()
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}
