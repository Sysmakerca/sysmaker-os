// ESP-IDF port: the serial line for provisioning (core/provision.cpp). Lines
// come in on the console: the UART console, and the chip's USB port
// (USB-Serial-JTAG) when it is the console or the second console, as on the
// ESP32-S3 house number. Answers go out on stdout, like the log, so they reach
// both. Only an unprovisioned board starts it.
#include "port_esp/esp_port.h"

#if defined(ESP_PLATFORM) && !defined(SYSMAKER_ARDUINO)

#include <algorithm>
#include <cstdio>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

#if CONFIG_ESP_CONSOLE_UART
#include "driver/uart.h"
#define SYSMAKER_SERIAL_UART 1
#endif
#if SOC_USB_SERIAL_JTAG_SUPPORTED && (CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG || CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG)
#include "driver/usb_serial_jtag.h"
#define SYSMAKER_SERIAL_USB 1
#endif

namespace sysmaker::esp {

namespace {

constexpr const char *TAG = "provision";
constexpr size_t kMaxLine = 8192;
constexpr uint32_t kPollMs = 20;

// A line being put together from one input.
struct LineBuffer {
    std::string text;
    bool overflow = false;

    // Adds bytes; true with `line` set when a line is complete.
    bool add(const uint8_t *data, size_t length, size_t &used, std::string &line)
    {
        for (used = 0; used < length;) {
            const char c = static_cast<char>(data[used++]);
            if (c == '\n') {
                const bool ok = !overflow;
                overflow = false;
                if (!text.empty() && text.back() == '\r') {
                    text.pop_back();
                }
                if (ok) {
                    line.swap(text);
                }
                text.clear();
                if (ok) {
                    return true;
                }
                continue;
            }
            if (text.size() >= kMaxLine) {
                overflow = true;  // dropped up to the next newline
                text.clear();
            }
            if (!overflow) {
                text.push_back(c);
            }
        }
        return false;
    }
};

class EspSerial : public port::Serial {
public:
    bool start() override
    {
        bool any = false;
#if SYSMAKER_SERIAL_UART
        if (!uart_is_driver_installed(static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM))) {
            uart_ = uart_driver_install(static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM), 2048, 0, 0, nullptr, 0) ==
                    ESP_OK;
        }
        any = any || uart_;
#endif
#if SYSMAKER_SERIAL_USB
        if (!usb_serial_jtag_is_driver_installed()) {
            usb_serial_jtag_driver_config_t config = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
            config.rx_buffer_size = 2048;
            usb_ = usb_serial_jtag_driver_install(&config) == ESP_OK;
        }
        any = any || usb_;
#endif
        if (!any) {
            ESP_LOGW(TAG, "no serial input on this build's console");
        }
        return any;
    }

    bool read_line(std::string &line, uint32_t ms) override
    {
        // Bytes left over from the last read come first.
        if (take(uart_line_, uart_left_, line) || take(usb_line_, usb_left_, line)) {
            return true;
        }
        uint32_t waited = 0;
        do {
            const uint32_t slice = std::min(kPollMs, ms - waited);
#if SYSMAKER_SERIAL_UART
            if (uart_) {
                uint8_t data[256];
                const int n = uart_read_bytes(static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM), data, sizeof data,
                                              pdMS_TO_TICKS(usb_ ? 1 : slice));
                if (n > 0) {
                    uart_left_.append(reinterpret_cast<char *>(data), static_cast<size_t>(n));
                    if (take(uart_line_, uart_left_, line)) {
                        return true;
                    }
                }
            }
#endif
#if SYSMAKER_SERIAL_USB
            if (usb_) {
                uint8_t data[256];
                const int n = usb_serial_jtag_read_bytes(data, sizeof data, pdMS_TO_TICKS(slice));
                if (n > 0) {
                    usb_left_.append(reinterpret_cast<char *>(data), static_cast<size_t>(n));
                    if (take(usb_line_, usb_left_, line)) {
                        return true;
                    }
                }
            }
#endif
            if (!uart_ && !usb_) {
                vTaskDelay(pdMS_TO_TICKS(slice));
            }
            waited += slice;
        } while (waited < ms);
        return false;
    }

    void write_line(std::string_view line) override
    {
        std::string text(line);
        text.push_back('\n');
        fwrite(text.data(), 1, text.size(), stdout);
        fflush(stdout);
    }

private:
    static bool take(LineBuffer &buffer, std::string &left, std::string &line)
    {
        if (left.empty()) {
            return false;
        }
        size_t used = 0;
        const bool done =
            buffer.add(reinterpret_cast<const uint8_t *>(left.data()), left.size(), used, line);
        left.erase(0, used);
        return done;
    }

    bool uart_ = false;
    bool usb_ = false;
    LineBuffer uart_line_;
    LineBuffer usb_line_;
    std::string uart_left_;
    std::string usb_left_;
};

}  // namespace

port::Serial *serial()
{
    static EspSerial serial;
    return &serial;
}

}  // namespace sysmaker::esp

#endif  // ESP_PLATFORM && !SYSMAKER_ARDUINO
