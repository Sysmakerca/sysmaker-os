// Arduino-ESP32 port: serial provisioning over the sketch's Serial (UART0,
// or the USB port when the board menu's "USB CDC On Boot" is on), the port
// the Serial Monitor and the provisioning tool open.
#if defined(ARDUINO) && defined(ESP_PLATFORM)

#include <Arduino.h>

#include <string>
#include <string_view>

namespace {

// Arduino's Serial is a macro (Serial0, HWCDCSerial or USBSerial), which
// would rename port::Serial: take the object first, then drop the macro.
auto &console()
{
    return Serial;
}

}  // namespace

#undef Serial

#include "port_esp/esp_port.h"

namespace sysmaker::esp {

namespace {

class ArduinoSerial : public port::Serial {
public:
    bool start() override
    {
#if !ARDUINO_USB_CDC_ON_BOOT
        // A sketch that never called console().begin() gets the console's speed.
        if (console().baudRate() == 0) {
            console().begin(115200);
        }
#else
        console().begin(115200);  // USB: the speed doesn't matter
#endif
        return true;
    }

    bool read_line(std::string &line, uint32_t timeout_ms) override
    {
        const uint32_t started = millis();
        while (true) {
            while (console().available() > 0) {
                const int c = console().read();
                if (c < 0) {
                    break;
                }
                if (c == '\n') {
                    const bool whole = !overflow_;
                    line.swap(buffer_);
                    buffer_.clear();
                    overflow_ = false;
                    if (whole) {
                        return true;
                    }
                    continue;
                }
                if (c == '\r') {
                    continue;
                }
                if (buffer_.size() < kMaxLine) {
                    buffer_.push_back(static_cast<char>(c));
                } else {
                    overflow_ = true;  // dropped once its end comes
                }
            }
            if (millis() - started >= timeout_ms) {
                return false;
            }
            delay(20);
        }
    }

    void write_line(std::string_view line) override
    {
        console().write(reinterpret_cast<const uint8_t *>(line.data()), line.size());
        console().write('\n');
        console().flush();
    }

private:
    static constexpr size_t kMaxLine = 8192;
    std::string buffer_;
    bool overflow_ = false;
};

ArduinoSerial s_serial;

}  // namespace

port::Serial *serial()
{
    return &s_serial;
}

}  // namespace sysmaker::esp

#endif  // ARDUINO && ESP_PLATFORM
