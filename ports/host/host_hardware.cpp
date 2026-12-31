// Host port: simulated pins. Outputs, PWM duties and LED strips are kept so
// the simulator can show them; inputs and analog values are set from its
// console (set_input, set_adc_mv). I2C has no devices on it.
#include <map>
#include <mutex>

#include "host_port.h"

namespace sysmaker::host {

namespace {

std::mutex s_mutex;
std::map<int, Pin> s_pins;
std::map<int, int> s_adc;                   // pin -> millivolts
std::map<int, int> s_pwm;                   // channel -> pin
std::map<int, std::vector<uint8_t>> s_strips;  // pin -> bytes
std::map<int, int> s_strip_pins;            // handle -> pin
int s_next_handle = 0;
std::function<void()> s_changed;

void changed()
{
    std::function<void()> notify;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        notify = s_changed;
    }
    if (notify) {
        notify();
    }
}

}  // namespace

std::vector<Pin> pins()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    std::vector<Pin> out;
    for (const auto &[number, pin] : s_pins) {
        out.push_back(pin);
    }
    return out;
}

void set_input(int pin, bool level)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        Pin &p = s_pins[pin];
        p.number = pin;
        p.level = level;
    }
    changed();
}

void set_adc_mv(int pin, int millivolts)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_adc[pin] = millivolts;
}

std::vector<uint8_t> strip_bytes(int pin)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto found = s_strips.find(pin);
    return found != s_strips.end() ? found->second : std::vector<uint8_t>();
}

void on_pins_changed(std::function<void()> notify)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_changed = std::move(notify);
}

}  // namespace sysmaker::host

namespace sysmaker::port::hardware {

using host::Pin;
using host::s_mutex;
using host::s_pins;

bool available()
{
    return true;
}

bool gpio_output(int pin, bool level)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        Pin &p = s_pins[pin];
        p = Pin{};
        p.number = pin;
        p.output = true;
        p.level = level;
    }
    host::changed();
    return pin >= 0;
}

bool gpio_input(int pin, hw::Pull pull)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    Pin &p = s_pins[pin];
    const bool level = p.output ? false : p.level;
    p = Pin{};
    p.number = pin;
    p.pull = pull;
    p.level = pull == hw::Pull::Up ? true : level;  // a pulled-up button reads high until pressed
    return pin >= 0;
}

bool gpio_write(int pin, bool level)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        Pin &p = s_pins[pin];
        p.number = pin;
        p.level = level;
    }
    host::changed();
    return pin >= 0;
}

bool gpio_read(int pin)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto found = s_pins.find(pin);
    return found != s_pins.end() && found->second.level;
}

int pwm_begin(int pin, uint32_t, uint8_t)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    int channel = 0;
    while (host::s_pwm.count(channel) != 0) {
        channel++;
    }
    host::s_pwm[channel] = pin;
    Pin &p = s_pins[pin];
    p = Pin{};
    p.number = pin;
    p.output = true;
    p.pwm_duty = 0;
    return channel;
}

bool pwm_write(int channel, uint32_t duty)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        const auto found = host::s_pwm.find(channel);
        if (found == host::s_pwm.end()) {
            return false;
        }
        s_pins[found->second].pwm_duty = static_cast<int>(duty);
    }
    host::changed();
    return true;
}

void pwm_end(int channel)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto found = host::s_pwm.find(channel);
    if (found != host::s_pwm.end()) {
        s_pins[found->second].pwm_duty = -1;
        host::s_pwm.erase(found);
    }
}

int adc_read_mv(int pin)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const auto found = host::s_adc.find(pin);
    return found != host::s_adc.end() ? found->second : 0;
}

int adc_read_raw(int pin)
{
    const int mv = adc_read_mv(pin);
    return mv * 4095 / 3100;
}

int i2c_begin(int bus, int, int, uint32_t)
{
    return bus;
}

bool i2c_probe(int, uint8_t)
{
    return false;
}

bool i2c_transfer(int, uint8_t, const uint8_t *, size_t, uint8_t *, size_t)
{
    return false;  // nothing on the simulated bus
}

void i2c_end(int) {}

int strip_begin(int pin, size_t bytes)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    const int handle = host::s_next_handle++;
    host::s_strip_pins[handle] = pin;
    host::s_strips[pin].assign(bytes, 0);
    return handle;
}

bool strip_show(int strip, const uint8_t *bytes, size_t length)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        const auto found = host::s_strip_pins.find(strip);
        if (found == host::s_strip_pins.end()) {
            return false;
        }
        host::s_strips[found->second].assign(bytes, bytes + length);
    }
    host::changed();
    return true;
}

void strip_end(int strip)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    host::s_strip_pins.erase(strip);
}

}  // namespace sysmaker::port::hardware
