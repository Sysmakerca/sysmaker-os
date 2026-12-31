#pragma once

// The hardware layer: pins, PWM, analog input, I2C, LED strips and buttons,
// the same on every port, for the device builder's boxes and for hand-written
// code. Pins are the chip's GPIO numbers. A call that the pin or the port
// can't do returns false (or -1) and logs why.
//
// Don't use the OS's own pin: the reset button (Options::reset_button_gpio,
// GPIO 0 by default, BOOT on most boards).
//
// ESP-IDF: gpio, LEDC (PWM), ADC oneshot with calibration, the I2C master
// driver, RMT (LED strips). Arduino-ESP32: the core's own calls (pinMode,
// ledcAttach, analogReadMilliVolts, Wire, rmtWrite). Host: simulated; the
// simulator shows pins and strips, and its console sets inputs.

#include <cstddef>
#include <cstdint>
#include <functional>

namespace sysmaker::hw {

enum class Pull : uint8_t { None, Up, Down };

namespace gpio {
bool output(int pin, bool level = false);
bool input(int pin, Pull pull = Pull::None);
bool write(int pin, bool level);
bool read(int pin);
}  // namespace gpio

// PWM on one pin, e.g. a dimmer or a servo (50 Hz, write_us).
class Pwm {
public:
    Pwm() = default;
    ~Pwm() { end(); }
    Pwm(const Pwm &) = delete;
    Pwm &operator=(const Pwm &) = delete;

    bool begin(int pin, uint32_t frequency_hz = 5000, uint8_t resolution_bits = 10);
    // 0.0 (off) to 1.0 (always on).
    bool write(float duty);
    // A pulse this long in each period.
    bool write_us(uint32_t pulse_us);
    void end();
    bool started() const { return channel_ >= 0; }

private:
    int channel_ = -1;
    uint32_t frequency_hz_ = 0;
    uint8_t resolution_bits_ = 0;
};

namespace adc {
// Calibrated millivolts on an ADC pin; -1 when it can't be read.
int read_mv(int pin);
// The raw reading (0 to the ADC's full scale); -1 when it can't be read.
int read_raw(int pin);
}  // namespace adc

// An I2C bus, as its master.
class I2c {
public:
    I2c() = default;
    ~I2c() { end(); }
    I2c(const I2c &) = delete;
    I2c &operator=(const I2c &) = delete;

    bool begin(int sda, int scl, uint32_t frequency_hz = 100000, int bus = 0);
    // Whether a device answers at `address` (7 bits).
    bool probe(uint8_t address);
    bool write(uint8_t address, const uint8_t *data, size_t length);
    bool read(uint8_t address, uint8_t *data, size_t length);
    // A write, then a read with a repeated start (a register read).
    bool write_read(uint8_t address, const uint8_t *out, size_t out_length, uint8_t *in, size_t in_length);
    void end();

private:
    int bus_ = -1;
};

enum class LedChip : uint8_t {
    Ws2812,      // WS2812B and alike: GRB, 800 kHz
    Sk6812Rgbw,  // GRBW
};

// An addressable LED strip on one pin.
class LedStrip {
public:
    LedStrip() = default;
    ~LedStrip() { end(); }
    LedStrip(const LedStrip &) = delete;
    LedStrip &operator=(const LedStrip &) = delete;

    bool begin(int pin, size_t count, LedChip chip = LedChip::Ws2812);
    size_t size() const { return count_; }
    void set(size_t index, uint8_t r, uint8_t g, uint8_t b, uint8_t w = 0);
    void fill(uint8_t r, uint8_t g, uint8_t b, uint8_t w = 0);
    void clear() { fill(0, 0, 0, 0); }
    // 0-255, applied when the strip is shown (255: as set).
    void brightness(uint8_t level) { brightness_ = level; }
    // Sends the colours to the strip.
    bool show();
    void end();

private:
    int handle_ = -1;
    size_t count_ = 0;
    uint8_t channels_ = 3;
    uint8_t brightness_ = 255;
    uint8_t *pixels_ = nullptr;  // r, g, b(, w) per LED, at full scale
    uint8_t *wire_ = nullptr;    // as the chip wants them, scaled
};

// A push button: polled every 10 ms on the app task, with a 30 ms debounce.
// Callbacks run on the app task.
class Button {
public:
    explicit Button(int pin, bool active_low = true, Pull pull = Pull::Up);
    ~Button();
    Button(const Button &) = delete;
    Button &operator=(const Button &) = delete;

    Button &on_press(std::function<void()> run);
    Button &on_release(std::function<void()> run);
    // Released before the long press time.
    Button &on_click(std::function<void()> run);
    // Held for `long_ms` (once per press).
    Button &on_long_press(std::function<void()> run, uint32_t long_ms = 1000);
    bool pressed() const { return pressed_; }

    // For the OS's app task.
    void poll(uint32_t now_ms);

private:
    int pin_;
    bool active_low_;
    bool pressed_ = false;
    bool raw_ = false;
    bool long_fired_ = false;
    uint32_t changed_ms_ = 0;
    uint32_t pressed_ms_ = 0;
    uint32_t long_ms_ = 1000;
    std::function<void()> press_, release_, click_, long_press_;
};

}  // namespace sysmaker::hw
