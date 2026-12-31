// Arduino-ESP32 port: the hardware layer (sysmaker/hw.h) through the core's
// own calls, so a sketch can mix them with its own pinMode, ledcWrite, Wire
// and rmtWrite: pins with pinMode/digitalWrite, PWM with ledcAttach (one per
// pin; the pin is the handle), analog input with analogReadMilliVolts, I2C
// with Wire and Wire1, LED strips with rmtWrite (10 MHz, one RMT channel each).
#include "port_esp/esp_port.h"

#if defined(ESP_PLATFORM) && defined(SYSMAKER_ARDUINO)

#include <Arduino.h>
#include <Wire.h>

#include <cstring>
#include <mutex>
#include <vector>

namespace sysmaker::port::hardware {

namespace {

std::mutex s_mutex;

TwoWire *bus_of(int bus)
{
    if (bus == 0) {
        return &Wire;
    }
#if SOC_I2C_NUM > 1
    if (bus == 1) {
        return &Wire1;
    }
#endif
    return nullptr;
}

struct Strip {
    int pin = -1;
    std::vector<rmt_data_t> symbols;
};
constexpr int kMaxStrips = 4;
Strip s_strips[kMaxStrips];

// WS2812 timings at 10 MHz (0.1 µs a tick): 0 = 0.3 µs high + 0.9 µs low,
// 1 = 0.9 µs high + 0.3 µs low; then at least 80 µs low to latch.
constexpr uint32_t kResolutionHz = 10 * 1000 * 1000;
constexpr uint16_t kShort = 3;
constexpr uint16_t kLong = 9;

}  // namespace

bool available()
{
    return true;
}

bool gpio_output(int pin, bool level)
{
    if (!GPIO_IS_VALID_OUTPUT_GPIO(pin)) {
        return false;
    }
    pinMode(pin, OUTPUT);
    digitalWrite(pin, level ? HIGH : LOW);
    return true;
}

bool gpio_input(int pin, hw::Pull pull)
{
    if (!GPIO_IS_VALID_GPIO(pin)) {
        return false;
    }
    pinMode(pin, pull == hw::Pull::Up ? INPUT_PULLUP : pull == hw::Pull::Down ? INPUT_PULLDOWN : INPUT);
    return true;
}

bool gpio_write(int pin, bool level)
{
    if (!GPIO_IS_VALID_OUTPUT_GPIO(pin)) {
        return false;
    }
    digitalWrite(pin, level ? HIGH : LOW);
    return true;
}

bool gpio_read(int pin)
{
    return GPIO_IS_VALID_GPIO(pin) && digitalRead(pin) == HIGH;
}

int pwm_begin(int pin, uint32_t frequency_hz, uint8_t resolution_bits)
{
    return ledcAttach(static_cast<uint8_t>(pin), frequency_hz, resolution_bits) ? pin : -1;
}

bool pwm_write(int channel, uint32_t duty)
{
    return ledcWrite(static_cast<uint8_t>(channel), duty);
}

void pwm_end(int channel)
{
    ledcDetach(static_cast<uint8_t>(channel));
}

int adc_read_mv(int pin)
{
    const int32_t mv = analogReadMilliVolts(static_cast<uint8_t>(pin));
    return mv >= 0 ? static_cast<int>(mv) : -1;
}

int adc_read_raw(int pin)
{
    return static_cast<int>(analogRead(static_cast<uint8_t>(pin)));
}

int i2c_begin(int bus, int sda, int scl, uint32_t frequency_hz)
{
    TwoWire *wire = bus_of(bus);
    if (wire == nullptr || !wire->begin(sda, scl, frequency_hz)) {
        return -1;
    }
    return bus;
}

bool i2c_probe(int bus, uint8_t address)
{
    TwoWire *wire = bus_of(bus);
    if (wire == nullptr) {
        return false;
    }
    wire->beginTransmission(address);
    return wire->endTransmission(true) == 0;
}

bool i2c_transfer(int bus, uint8_t address, const uint8_t *out, size_t out_length, uint8_t *in, size_t in_length)
{
    TwoWire *wire = bus_of(bus);
    if (wire == nullptr) {
        return false;
    }
    if (out_length > 0 || in_length == 0) {
        wire->beginTransmission(address);
        if (out_length > 0 && wire->write(out, out_length) != out_length) {
            wire->endTransmission(true);
            return false;
        }
        // A read follows with a repeated start.
        if (wire->endTransmission(in_length == 0) != 0) {
            return false;
        }
    }
    if (in_length == 0) {
        return true;
    }
    if (wire->requestFrom(address, in_length, true) != in_length) {
        return false;
    }
    for (size_t i = 0; i < in_length; i++) {
        in[i] = static_cast<uint8_t>(wire->read());
    }
    return true;
}

void i2c_end(int bus)
{
    if (TwoWire *wire = bus_of(bus)) {
        wire->end();
    }
}

int strip_begin(int pin, size_t bytes)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    for (int i = 0; i < kMaxStrips; i++) {
        if (s_strips[i].pin < 0) {
            if (!rmtInit(pin, RMT_TX_MODE, RMT_MEM_NUM_BLOCKS_1, kResolutionHz)) {
                return -1;
            }
            s_strips[i].pin = pin;
            s_strips[i].symbols.resize(bytes * 8);
            return i;
        }
    }
    return -1;
}

bool strip_show(int strip, const uint8_t *bytes, size_t length)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (strip < 0 || strip >= kMaxStrips || s_strips[strip].pin < 0) {
        return false;
    }
    std::vector<rmt_data_t> &symbols = s_strips[strip].symbols;
    if (symbols.size() < length * 8) {
        symbols.resize(length * 8);
    }
    size_t n = 0;
    for (size_t i = 0; i < length; i++) {
        for (int bit = 7; bit >= 0; bit--) {
            const bool one = (bytes[i] >> bit) & 1;
            rmt_data_t &symbol = symbols[n++];
            symbol.level0 = 1;
            symbol.duration0 = one ? kLong : kShort;
            symbol.level1 = 0;
            symbol.duration1 = one ? kShort : kLong;
        }
    }
    const bool sent = rmtWrite(s_strips[strip].pin, symbols.data(), n, 1000);
    delayMicroseconds(80);  // the latch
    return sent;
}

void strip_end(int strip)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (strip >= 0 && strip < kMaxStrips && s_strips[strip].pin >= 0) {
        rmtDeinit(s_strips[strip].pin);
        s_strips[strip].pin = -1;
        s_strips[strip].symbols.clear();
        s_strips[strip].symbols.shrink_to_fit();
    }
}

}  // namespace sysmaker::port::hardware

#endif  // ESP_PLATFORM && SYSMAKER_ARDUINO
