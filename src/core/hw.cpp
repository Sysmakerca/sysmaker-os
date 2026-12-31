// The hardware layer (hw.h) over the port's pin functions (port.h,
// port::hardware). Buttons are polled on the app task.
#include "sysmaker/hw.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "core/internal.h"

namespace sysmaker::hw {

namespace {

constexpr const char *TAG = "hw";
constexpr uint32_t kButtonPollMs = 10;
constexpr uint32_t kDebounceMs = 30;

namespace ph = port::hardware;

bool available()
{
    if (!ph::available()) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            SM_LOGW(TAG, "this port has no hardware layer");
        }
        return false;
    }
    return true;
}

bool reserved(int pin)
{
    if (pin >= 0 && pin == core::options().reset_button_gpio) {
        SM_LOGW(TAG, "GPIO %d is the OS's reset button", pin);
        return true;
    }
    return false;
}

std::mutex s_buttons_mutex;
std::vector<Button *> s_buttons;
uint32_t s_poll_timer = 0;

}  // namespace

namespace gpio {

bool output(int pin, bool level)
{
    return available() && !reserved(pin) && ph::gpio_output(pin, level);
}

bool input(int pin, Pull pull)
{
    return available() && !reserved(pin) && ph::gpio_input(pin, pull);
}

bool write(int pin, bool level)
{
    return available() && ph::gpio_write(pin, level);
}

bool read(int pin)
{
    return available() && ph::gpio_read(pin);
}

}  // namespace gpio

bool Pwm::begin(int pin, uint32_t frequency_hz, uint8_t resolution_bits)
{
    end();
    if (!available() || reserved(pin) || frequency_hz == 0 || resolution_bits < 1 || resolution_bits > 20) {
        return false;
    }
    channel_ = ph::pwm_begin(pin, frequency_hz, resolution_bits);
    frequency_hz_ = frequency_hz;
    resolution_bits_ = resolution_bits;
    return channel_ >= 0;
}

bool Pwm::write(float duty)
{
    if (channel_ < 0) {
        return false;
    }
    const float clamped = std::clamp(duty, 0.0f, 1.0f);
    const uint32_t full = (1u << resolution_bits_) - 1;
    return ph::pwm_write(channel_, static_cast<uint32_t>(std::lround(clamped * full)));
}

bool Pwm::write_us(uint32_t pulse_us)
{
    if (channel_ < 0 || frequency_hz_ == 0) {
        return false;
    }
    const double period_us = 1e6 / frequency_hz_;
    return write(static_cast<float>(pulse_us / period_us));
}

void Pwm::end()
{
    if (channel_ >= 0) {
        ph::pwm_end(channel_);
        channel_ = -1;
    }
}

namespace adc {

int read_mv(int pin)
{
    return available() ? ph::adc_read_mv(pin) : -1;
}

int read_raw(int pin)
{
    return available() ? ph::adc_read_raw(pin) : -1;
}

}  // namespace adc

bool I2c::begin(int sda, int scl, uint32_t frequency_hz, int bus)
{
    end();
    if (!available() || reserved(sda) || reserved(scl)) {
        return false;
    }
    bus_ = ph::i2c_begin(bus, sda, scl, frequency_hz);
    return bus_ >= 0;
}

bool I2c::probe(uint8_t address)
{
    return bus_ >= 0 && ph::i2c_probe(bus_, address);
}

bool I2c::write(uint8_t address, const uint8_t *data, size_t length)
{
    return bus_ >= 0 && ph::i2c_transfer(bus_, address, data, length, nullptr, 0);
}

bool I2c::read(uint8_t address, uint8_t *data, size_t length)
{
    return bus_ >= 0 && ph::i2c_transfer(bus_, address, nullptr, 0, data, length);
}

bool I2c::write_read(uint8_t address, const uint8_t *out, size_t out_length, uint8_t *in, size_t in_length)
{
    return bus_ >= 0 && ph::i2c_transfer(bus_, address, out, out_length, in, in_length);
}

void I2c::end()
{
    if (bus_ >= 0) {
        ph::i2c_end(bus_);
        bus_ = -1;
    }
}

bool LedStrip::begin(int pin, size_t count, LedChip chip)
{
    end();
    if (!available() || reserved(pin) || count == 0) {
        return false;
    }
    channels_ = chip == LedChip::Sk6812Rgbw ? 4 : 3;
    pixels_ = static_cast<uint8_t *>(calloc(count, 4));
    wire_ = static_cast<uint8_t *>(calloc(count, channels_));
    if (pixels_ == nullptr || wire_ == nullptr) {
        end();
        return false;
    }
    count_ = count;
    handle_ = ph::strip_begin(pin, count * channels_);
    if (handle_ < 0) {
        end();
        return false;
    }
    return true;
}

void LedStrip::set(size_t index, uint8_t r, uint8_t g, uint8_t b, uint8_t w)
{
    if (pixels_ == nullptr || index >= count_) {
        return;
    }
    uint8_t *pixel = pixels_ + index * 4;
    pixel[0] = r;
    pixel[1] = g;
    pixel[2] = b;
    pixel[3] = w;
}

void LedStrip::fill(uint8_t r, uint8_t g, uint8_t b, uint8_t w)
{
    for (size_t i = 0; i < count_; i++) {
        set(i, r, g, b, w);
    }
}

bool LedStrip::show()
{
    if (handle_ < 0) {
        return false;
    }
    const auto scale = [this](uint8_t value) {
        return static_cast<uint8_t>((static_cast<uint16_t>(value) * brightness_ + 127) / 255);
    };
    for (size_t i = 0; i < count_; i++) {
        const uint8_t *pixel = pixels_ + i * 4;
        uint8_t *out = wire_ + i * channels_;
        // WS2812 and SK6812 take green first.
        out[0] = scale(pixel[1]);
        out[1] = scale(pixel[0]);
        out[2] = scale(pixel[2]);
        if (channels_ == 4) {
            out[3] = scale(pixel[3]);
        }
    }
    return ph::strip_show(handle_, wire_, count_ * channels_);
}

void LedStrip::end()
{
    if (handle_ >= 0) {
        ph::strip_end(handle_);
        handle_ = -1;
    }
    free(pixels_);
    free(wire_);
    pixels_ = nullptr;
    wire_ = nullptr;
    count_ = 0;
}

Button::Button(int pin, bool active_low, Pull pull) : pin_(pin), active_low_(active_low)
{
    gpio::input(pin, pull);
    raw_ = false;
    std::lock_guard<std::mutex> lock(s_buttons_mutex);
    s_buttons.push_back(this);
    if (s_poll_timer == 0) {
        s_poll_timer = core::app_timers().add(kButtonPollMs, kButtonPollMs, core::buttons_poll);
    }
}

Button::~Button()
{
    std::lock_guard<std::mutex> lock(s_buttons_mutex);
    s_buttons.erase(std::remove(s_buttons.begin(), s_buttons.end(), this), s_buttons.end());
}

Button &Button::on_press(std::function<void()> run)
{
    press_ = std::move(run);
    return *this;
}

Button &Button::on_release(std::function<void()> run)
{
    release_ = std::move(run);
    return *this;
}

Button &Button::on_click(std::function<void()> run)
{
    click_ = std::move(run);
    return *this;
}

Button &Button::on_long_press(std::function<void()> run, uint32_t long_ms)
{
    long_press_ = std::move(run);
    long_ms_ = std::max<uint32_t>(long_ms, kDebounceMs);
    return *this;
}

void Button::poll(uint32_t now_ms)
{
    const bool level = gpio::read(pin_);
    const bool down = active_low_ ? !level : level;
    if (down != raw_) {
        raw_ = down;
        changed_ms_ = now_ms;
        return;
    }
    if (down != pressed_ && now_ms - changed_ms_ >= kDebounceMs) {
        pressed_ = down;
        if (down) {
            pressed_ms_ = now_ms;
            long_fired_ = false;
            if (press_) {
                press_();
            }
        } else {
            if (release_) {
                release_();
            }
            if (!long_fired_ && click_) {
                click_();
            }
        }
        return;
    }
    if (pressed_ && !long_fired_ && long_press_ && now_ms - pressed_ms_ >= long_ms_) {
        long_fired_ = true;
        long_press_();
    }
}

}  // namespace sysmaker::hw

namespace sysmaker::core {

void buttons_poll()
{
    const uint32_t now = static_cast<uint32_t>(uptime_us() / 1000);
    std::vector<hw::Button *> buttons;
    {
        std::lock_guard<std::mutex> lock(hw::s_buttons_mutex);
        buttons = hw::s_buttons;
    }
    for (hw::Button *button : buttons) {
        button->poll(now);
    }
}

}  // namespace sysmaker::core
