// Host port: the platform. The tests swap parts (a fake MQTT client) by
// writing to platform() before they start the pieces they test.
#include "host_port.h"

namespace sysmaker::port {

Platform &platform()
{
    static Platform platform = [] {
        Platform p;
        p.system = host::system();
        p.log = host::log();
        p.storage = host::storage();
        p.wifi = nullptr;  // the computer is on its network already
        p.mqtt = host::mqtt();
        p.http = host::http();
        p.ota = nullptr;
        p.crypto = host::crypto();
        p.crash = nullptr;
        p.ble = nullptr;
        p.serial = host::config().serial_pty ? host::serial() : nullptr;
        return p;
    }();
    return platform;
}

}  // namespace sysmaker::port
