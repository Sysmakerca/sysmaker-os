// SysMaker OS on ESP-IDF through PlatformIO: a device with nothing of its own.
#include <sysmaker/sysmaker.h>

extern "C" void app_main(void)
{
    static sysmaker::Device device;
    device.name = "SysMaker PlatformIO";
    sysmaker::on_command("hello", [](const sysmaker::Command &) {
        sysmaker::events::raise("hello.said", "hello from PlatformIO");
        return true;
    });
    sysmaker::start(device);
}
