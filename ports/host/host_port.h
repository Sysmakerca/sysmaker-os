#pragma once

// The host port: SysMaker OS on Linux (or macOS), for the unit tests and the
// simulator. Tasks are threads, storage is a JSON file (or memory), MQTT is a
// small MQTT 3.1.1 client over OpenSSL, the pages are a small HTTP server,
// the pins are simulated, and serial provisioning can use a pseudo-terminal.
// No Wi-Fi (the computer is on its network already), no Bluetooth, no
// firmware updates, no crash reports.

#include <array>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "sysmaker/port.h"

namespace sysmaker::host {

struct Config {
    std::string state_file;              // where storage lives; "" keeps it in memory
    uint16_t http_port = 8080;           // what the OS's port 80 becomes
    std::string firmware_version = "0.0.0";
    std::string project = "sysmaker-sim";
    std::array<uint8_t, 6> mac = {0x02, 0x53, 0x4d, 0x00, 0x00, 0x01};  // locally administered
    bool quiet = false;                  // no log lines on stdout (tests)
    bool serial_pty = false;             // serial provisioning on a pseudo-terminal (host_serial.cpp)
};

// Set before sysmaker::start().
Config &config();

// What System::restart() does. The default runs the program again (exec), as
// a board restarts; the tests record it instead.
void on_restart(std::function<void()> handler);

// Factory data, as provisioning would write it.
void set_factory(const port::FactoryData &data);
void clear_factory();

// The simulated pins.
struct Pin {
    int number = 0;
    bool output = false;
    bool level = false;
    hw::Pull pull = hw::Pull::None;
    int pwm_duty = -1;  // the duty when it is a PWM pin
};
std::vector<Pin> pins();
// An input's level, as a button or a sensor would set it.
void set_input(int pin, bool level);
void set_adc_mv(int pin, int millivolts);
// The bytes the strip on `pin` last showed (in the chip's order).
std::vector<uint8_t> strip_bytes(int pin);
// Called after each change of a pin or a strip (the simulator redraws).
void on_pins_changed(std::function<void()> changed);

// The last log lines (all of them, with quiet too), for the tests.
std::vector<std::string> log_lines();
void clear_log_lines();

// The port's parts.
port::System *system();
port::Log *log();
port::Storage *storage();
port::Mqtt *mqtt();
// Another MQTT client (the tests use more than one); it is never deleted.
port::Mqtt *new_mqtt();
port::Http *http();
port::Crypto *crypto();
port::Serial *serial();

}  // namespace sysmaker::host
