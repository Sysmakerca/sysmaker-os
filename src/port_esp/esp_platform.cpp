// ESP-IDF port: the platform, put together from the port's parts.
#include "port_esp/esp_port.h"

#if defined(ESP_PLATFORM)

#include "sdkconfig.h"

// Serial provisioning: always on Arduino, a menuconfig option on ESP-IDF.
#if defined(SYSMAKER_ARDUINO) || defined(CONFIG_SYSMAKER_SERIAL_PROVISIONING)
#define SYSMAKER_SERIAL 1
#endif

namespace sysmaker::port {

Platform &platform()
{
    static Platform platform = [] {
        Platform p;
        p.system = esp::system();
        p.log = esp::log();
        p.storage = esp::storage();
        p.wifi = esp::wifi();
        p.mqtt = esp::mqtt();
        p.http = esp::http();
        p.ota = esp::ota();
        p.crypto = esp::crypto();
        p.crash = esp::crash();
        p.ble = esp::ble();
#if SYSMAKER_SERIAL
        p.serial = esp::serial();
#endif
        return p;
    }();
    return platform;
}

}  // namespace sysmaker::port

#endif  // ESP_PLATFORM
