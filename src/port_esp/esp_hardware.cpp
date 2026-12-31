// ESP-IDF port: the pin functions behind the hardware layer (sysmaker/hw.h):
// gpio, LEDC (PWM), ADC oneshot with calibration, the I2C master driver and
// RMT (LED strips). Each function stands alone, so a firmware carries only the
// drivers it uses. Arduino has its own (port_arduino/arduino_hardware.cpp).
#include "port_esp/esp_port.h"

#if defined(ESP_PLATFORM) && !defined(SYSMAKER_ARDUINO)

#include <array>
#include <mutex>
#include <vector>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "soc/soc_caps.h"

namespace sysmaker::port::hardware {

namespace {

constexpr const char *TAG = "hw";

bool valid(int pin, bool output)
{
    if (pin < 0 || !GPIO_IS_VALID_GPIO(pin) || (output && !GPIO_IS_VALID_OUTPUT_GPIO(pin))) {
        ESP_LOGW(TAG, "GPIO %d can't be %s on this chip", pin, output ? "an output" : "used");
        return false;
    }
    return true;
}

}  // namespace

bool available()
{
    return true;
}

// --- GPIO ---------------------------------------------------------------------------

bool gpio_output(int pin, bool level)
{
    if (!valid(pin, true)) {
        return false;
    }
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << pin;
    io.mode = GPIO_MODE_INPUT_OUTPUT;  // reads back what it drives
    return gpio_config(&io) == ESP_OK && gpio_set_level(static_cast<gpio_num_t>(pin), level ? 1 : 0) == ESP_OK;
}

bool gpio_input(int pin, hw::Pull pull)
{
    if (!valid(pin, false)) {
        return false;
    }
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << pin;
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = pull == hw::Pull::Up ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE;
    io.pull_down_en = pull == hw::Pull::Down ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE;
    return gpio_config(&io) == ESP_OK;
}

bool gpio_write(int pin, bool level)
{
    return pin >= 0 && gpio_set_level(static_cast<gpio_num_t>(pin), level ? 1 : 0) == ESP_OK;
}

bool gpio_read(int pin)
{
    return pin >= 0 && gpio_get_level(static_cast<gpio_num_t>(pin)) != 0;
}

// --- PWM (LEDC, low-speed mode) -----------------------------------------------------

namespace {

struct PwmTimer {
    uint32_t frequency_hz = 0;
    uint8_t resolution_bits = 0;
    int users = 0;
};

std::mutex s_pwm_mutex;
std::array<PwmTimer, LEDC_TIMER_MAX> s_pwm_timers{};
std::array<int, SOC_LEDC_CHANNEL_NUM> s_pwm_channels = [] {
    std::array<int, SOC_LEDC_CHANNEL_NUM> channels{};
    channels.fill(-1);  // the timer each channel uses, -1 when free
    return channels;
}();

}  // namespace

int pwm_begin(int pin, uint32_t frequency_hz, uint8_t resolution_bits)
{
    if (!valid(pin, true)) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(s_pwm_mutex);
    int channel = -1;
    for (size_t i = 0; i < s_pwm_channels.size(); i++) {
        if (s_pwm_channels[i] < 0) {
            channel = static_cast<int>(i);
            break;
        }
    }
    if (channel < 0) {
        ESP_LOGW(TAG, "every PWM channel is in use");
        return -1;
    }
    // A timer with the same frequency and resolution, or a free one.
    int timer = -1;
    for (size_t i = 0; i < s_pwm_timers.size() && timer < 0; i++) {
        const PwmTimer &t = s_pwm_timers[i];
        if (t.users > 0 && t.frequency_hz == frequency_hz && t.resolution_bits == resolution_bits) {
            timer = static_cast<int>(i);
        }
    }
    for (size_t i = 0; i < s_pwm_timers.size() && timer < 0; i++) {
        if (s_pwm_timers[i].users == 0) {
            ledc_timer_config_t config = {};
            config.speed_mode = LEDC_LOW_SPEED_MODE;
            config.duty_resolution = static_cast<ledc_timer_bit_t>(resolution_bits);
            config.timer_num = static_cast<ledc_timer_t>(i);
            config.freq_hz = frequency_hz;
            config.clk_cfg = LEDC_AUTO_CLK;
            const esp_err_t err = ledc_timer_config(&config);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "PWM at %u Hz with %u bits isn't possible (%s)", static_cast<unsigned>(frequency_hz),
                         resolution_bits, esp_err_to_name(err));
                return -1;
            }
            s_pwm_timers[i] = {frequency_hz, resolution_bits, 0};
            timer = static_cast<int>(i);
        }
    }
    if (timer < 0) {
        ESP_LOGW(TAG, "every PWM timer is in use (at most %d frequencies)", LEDC_TIMER_MAX);
        return -1;
    }
    ledc_channel_config_t config = {};
    config.gpio_num = pin;
    config.speed_mode = LEDC_LOW_SPEED_MODE;
    config.channel = static_cast<ledc_channel_t>(channel);
    config.timer_sel = static_cast<ledc_timer_t>(timer);
    config.duty = 0;
    if (ledc_channel_config(&config) != ESP_OK) {
        return -1;
    }
    s_pwm_timers[timer].users++;
    s_pwm_channels[channel] = timer;
    return channel;
}

bool pwm_write(int channel, uint32_t duty)
{
    if (channel < 0 || channel >= static_cast<int>(s_pwm_channels.size())) {
        return false;
    }
    const auto c = static_cast<ledc_channel_t>(channel);
    return ledc_set_duty(LEDC_LOW_SPEED_MODE, c, duty) == ESP_OK && ledc_update_duty(LEDC_LOW_SPEED_MODE, c) == ESP_OK;
}

void pwm_end(int channel)
{
    std::lock_guard<std::mutex> lock(s_pwm_mutex);
    if (channel < 0 || channel >= static_cast<int>(s_pwm_channels.size()) || s_pwm_channels[channel] < 0) {
        return;
    }
    ledc_stop(LEDC_LOW_SPEED_MODE, static_cast<ledc_channel_t>(channel), 0);
    PwmTimer &timer = s_pwm_timers[s_pwm_channels[channel]];
    if (--timer.users == 0) {
        ledc_timer_rst(LEDC_LOW_SPEED_MODE, static_cast<ledc_timer_t>(s_pwm_channels[channel]));
    }
    s_pwm_channels[channel] = -1;
}

// --- Analog input (ADC oneshot) -----------------------------------------------------

namespace {

struct AdcChannel {
    int pin = -1;
    adc_unit_t unit = ADC_UNIT_1;
    adc_channel_t channel = ADC_CHANNEL_0;
    adc_cali_handle_t cali = nullptr;
};

std::mutex s_adc_mutex;
std::array<adc_oneshot_unit_handle_t, SOC_ADC_PERIPH_NUM> s_adc_units{};
std::vector<AdcChannel> s_adc_channels;

// The pin's channel, set up on first use.
AdcChannel *adc_channel(int pin)
{
    for (AdcChannel &c : s_adc_channels) {
        if (c.pin == pin) {
            return &c;
        }
    }
    AdcChannel c;
    c.pin = pin;
    if (pin < 0 || adc_oneshot_io_to_channel(pin, &c.unit, &c.channel) != ESP_OK) {
        ESP_LOGW(TAG, "GPIO %d isn't an analog input", pin);
        return nullptr;
    }
    adc_oneshot_unit_handle_t &unit = s_adc_units[c.unit];
    if (unit == nullptr) {
        adc_oneshot_unit_init_cfg_t config = {};
        config.unit_id = c.unit;
        if (adc_oneshot_new_unit(&config, &unit) != ESP_OK) {
            ESP_LOGW(TAG, "ADC %d is busy", static_cast<int>(c.unit) + 1);
            unit = nullptr;
            return nullptr;
        }
    }
    adc_oneshot_chan_cfg_t channel = {};
    channel.atten = ADC_ATTEN_DB_12;  // up to about 3.1 V
    channel.bitwidth = ADC_BITWIDTH_DEFAULT;
    if (adc_oneshot_config_channel(unit, c.channel, &channel) != ESP_OK) {
        return nullptr;
    }
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali = {};
    cali.unit_id = c.unit;
    cali.chan = c.channel;
    cali.atten = ADC_ATTEN_DB_12;
    cali.bitwidth = ADC_BITWIDTH_DEFAULT;
    if (adc_cali_create_scheme_curve_fitting(&cali, &c.cali) != ESP_OK) {
        c.cali = nullptr;
    }
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    adc_cali_line_fitting_config_t cali = {};
    cali.unit_id = c.unit;
    cali.atten = ADC_ATTEN_DB_12;
    cali.bitwidth = ADC_BITWIDTH_DEFAULT;
    if (adc_cali_create_scheme_line_fitting(&cali, &c.cali) != ESP_OK) {
        c.cali = nullptr;
    }
#endif
    s_adc_channels.push_back(c);
    return &s_adc_channels.back();
}

}  // namespace

int adc_read_raw(int pin)
{
    std::lock_guard<std::mutex> lock(s_adc_mutex);
    AdcChannel *c = adc_channel(pin);
    int raw = 0;
    if (c == nullptr || adc_oneshot_read(s_adc_units[c->unit], c->channel, &raw) != ESP_OK) {
        return -1;
    }
    return raw;
}

int adc_read_mv(int pin)
{
    std::lock_guard<std::mutex> lock(s_adc_mutex);
    AdcChannel *c = adc_channel(pin);
    int raw = 0;
    if (c == nullptr || adc_oneshot_read(s_adc_units[c->unit], c->channel, &raw) != ESP_OK) {
        return -1;
    }
    int mv = 0;
    if (c->cali != nullptr && adc_cali_raw_to_voltage(c->cali, raw, &mv) == ESP_OK) {
        return mv;
    }
    // Uncalibrated: the nominal full scale at 12 dB, about 3.1 V.
    return static_cast<int>(static_cast<int64_t>(raw) * 3100 / ((1 << SOC_ADC_RTC_MAX_BITWIDTH) - 1));
}

// --- I2C (master) -------------------------------------------------------------------

namespace {

constexpr int kI2cTimeoutMs = 100;

struct I2cDevice {
    uint8_t address;
    i2c_master_dev_handle_t handle;
};

struct I2cBus {
    i2c_master_bus_handle_t handle = nullptr;
    uint32_t frequency_hz = 100000;
    std::vector<I2cDevice> devices;
};

std::mutex s_i2c_mutex;
std::array<I2cBus, SOC_I2C_NUM> s_i2c{};

i2c_master_dev_handle_t i2c_device(I2cBus &bus, uint8_t address)
{
    for (const I2cDevice &device : bus.devices) {
        if (device.address == address) {
            return device.handle;
        }
    }
    i2c_device_config_t config = {};
    config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    config.device_address = address;
    config.scl_speed_hz = bus.frequency_hz;
    i2c_master_dev_handle_t handle = nullptr;
    if (i2c_master_bus_add_device(bus.handle, &config, &handle) != ESP_OK) {
        return nullptr;
    }
    bus.devices.push_back({address, handle});
    return handle;
}

}  // namespace

int i2c_begin(int bus, int sda, int scl, uint32_t frequency_hz)
{
    if (bus < 0 || bus >= static_cast<int>(s_i2c.size())) {
        ESP_LOGW(TAG, "there is no I2C bus %d on this chip", bus);
        return -1;
    }
    if (!valid(sda, true) || !valid(scl, true)) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(s_i2c_mutex);
    I2cBus &b = s_i2c[bus];
    if (b.handle != nullptr) {
        ESP_LOGW(TAG, "I2C bus %d is in use", bus);
        return -1;
    }
    i2c_master_bus_config_t config = {};
    config.i2c_port = bus;
    config.sda_io_num = static_cast<gpio_num_t>(sda);
    config.scl_io_num = static_cast<gpio_num_t>(scl);
    config.clk_source = I2C_CLK_SRC_DEFAULT;
    config.glitch_ignore_cnt = 7;
    config.flags.enable_internal_pullup = true;
    const esp_err_t err = i2c_new_master_bus(&config, &b.handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "I2C bus %d didn't start (%s)", bus, esp_err_to_name(err));
        b.handle = nullptr;
        return -1;
    }
    b.frequency_hz = frequency_hz;
    return bus;
}

bool i2c_probe(int bus, uint8_t address)
{
    std::lock_guard<std::mutex> lock(s_i2c_mutex);
    return bus >= 0 && bus < static_cast<int>(s_i2c.size()) && s_i2c[bus].handle != nullptr &&
           i2c_master_probe(s_i2c[bus].handle, address, kI2cTimeoutMs) == ESP_OK;
}

bool i2c_transfer(int bus, uint8_t address, const uint8_t *out, size_t out_length, uint8_t *in, size_t in_length)
{
    std::lock_guard<std::mutex> lock(s_i2c_mutex);
    if (bus < 0 || bus >= static_cast<int>(s_i2c.size()) || s_i2c[bus].handle == nullptr) {
        return false;
    }
    i2c_master_dev_handle_t device = i2c_device(s_i2c[bus], address);
    if (device == nullptr) {
        return false;
    }
    if (out_length > 0 && in_length > 0) {
        return i2c_master_transmit_receive(device, out, out_length, in, in_length, kI2cTimeoutMs) == ESP_OK;
    }
    if (out_length > 0) {
        return i2c_master_transmit(device, out, out_length, kI2cTimeoutMs) == ESP_OK;
    }
    return in_length > 0 && i2c_master_receive(device, in, in_length, kI2cTimeoutMs) == ESP_OK;
}

void i2c_end(int bus)
{
    std::lock_guard<std::mutex> lock(s_i2c_mutex);
    if (bus < 0 || bus >= static_cast<int>(s_i2c.size()) || s_i2c[bus].handle == nullptr) {
        return;
    }
    I2cBus &b = s_i2c[bus];
    for (const I2cDevice &device : b.devices) {
        i2c_master_bus_rm_device(device.handle);
    }
    b.devices.clear();
    i2c_del_master_bus(b.handle);
    b.handle = nullptr;
}

// --- LED strips (RMT) ---------------------------------------------------------------

namespace {

constexpr uint32_t kRmtResolutionHz = 10 * 1000 * 1000;  // 0.1 µs per tick
constexpr int kMaxStrips = 4;

struct Strip {
    rmt_channel_handle_t channel = nullptr;
    rmt_encoder_handle_t encoder = nullptr;
};

std::mutex s_strip_mutex;
std::array<Strip, kMaxStrips> s_strips{};

void strip_free(Strip &strip)
{
    if (strip.channel != nullptr) {
        rmt_disable(strip.channel);
        rmt_del_channel(strip.channel);
    }
    if (strip.encoder != nullptr) {
        rmt_del_encoder(strip.encoder);
    }
    strip = Strip{};
}

}  // namespace

int strip_begin(int pin, size_t)
{
    if (!valid(pin, true)) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(s_strip_mutex);
    int index = -1;
    for (int i = 0; i < kMaxStrips; i++) {
        if (s_strips[i].channel == nullptr) {
            index = i;
            break;
        }
    }
    if (index < 0) {
        ESP_LOGW(TAG, "at most %d LED strips", kMaxStrips);
        return -1;
    }
    Strip &strip = s_strips[index];
    rmt_tx_channel_config_t channel = {};
    channel.gpio_num = static_cast<gpio_num_t>(pin);
    channel.clk_src = RMT_CLK_SRC_DEFAULT;
    channel.resolution_hz = kRmtResolutionHz;
    channel.mem_block_symbols = SOC_RMT_MEM_WORDS_PER_CHANNEL;
    channel.trans_queue_depth = 4;
    esp_err_t err = rmt_new_tx_channel(&channel, &strip.channel);
    if (err == ESP_OK) {
        // WS2812 / SK6812 bits: 0 = 0.3 µs high, 0.9 µs low; 1 = 0.9 µs high, 0.3 µs low.
        rmt_bytes_encoder_config_t bytes = {};
        bytes.bit0.level0 = 1;
        bytes.bit0.duration0 = 3;
        bytes.bit0.level1 = 0;
        bytes.bit0.duration1 = 9;
        bytes.bit1.level0 = 1;
        bytes.bit1.duration0 = 9;
        bytes.bit1.level1 = 0;
        bytes.bit1.duration1 = 3;
        bytes.flags.msb_first = 1;
        err = rmt_new_bytes_encoder(&bytes, &strip.encoder);
    }
    if (err == ESP_OK) {
        err = rmt_enable(strip.channel);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "the LED strip on GPIO %d didn't start (%s)", pin, esp_err_to_name(err));
        strip_free(strip);
        return -1;
    }
    return index;
}

bool strip_show(int index, const uint8_t *bytes, size_t length)
{
    std::lock_guard<std::mutex> lock(s_strip_mutex);
    if (index < 0 || index >= kMaxStrips || s_strips[index].channel == nullptr) {
        return false;
    }
    Strip &strip = s_strips[index];
    rmt_transmit_config_t config = {};
    config.loop_count = 0;
    if (rmt_transmit(strip.channel, strip.encoder, bytes, length, &config) != ESP_OK ||
        rmt_tx_wait_all_done(strip.channel, 1000) != ESP_OK) {
        return false;
    }
    esp_rom_delay_us(80);  // the reset: the line low for over 50 µs
    rmt_encoder_reset(strip.encoder);
    return true;
}

void strip_end(int index)
{
    std::lock_guard<std::mutex> lock(s_strip_mutex);
    if (index >= 0 && index < kMaxStrips) {
        strip_free(s_strips[index]);
    }
}

}  // namespace sysmaker::port::hardware

#endif  // ESP_PLATFORM && !SYSMAKER_ARDUINO
