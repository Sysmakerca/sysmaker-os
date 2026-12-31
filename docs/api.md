# SysMaker OS's API

Everything a device's code calls is in `src/sysmaker/` (one include:
`<sysmaker/sysmaker.h>`, or `<SysMakerOS.h>` on Arduino), the same on every
port. The headers say each call's rules; `Doxyfile` builds the reference from
them (`doxygen docs/Doxyfile`, into `docs/api/`).

## Start

```cpp
#include <sysmaker/sysmaker.h>

extern "C" void app_main(void)
{
    // Handlers first: start() may connect straight away.
    sysmaker::on_command("display", display_command);
    sysmaker::on_identify(blink);

    static sysmaker::Device device;        // start() keeps it
    device.name = "House number";          // status page, setup page, mDNS
    device.manifest = kManifest;           // what the device does (README, "The manifest")
    device.start = start_leds;             // once, before Bluetooth and the network
    device.page = [](std::vector<sysmaker::PageRow> &rows) {
        rows.emplace_back("Showing", current_text());
    };
    sysmaker::start(device);               // returns once it all runs
}
```

`Device::options` overrides what the port would take from its configuration
(on ESP-IDF, menuconfig's "SysMaker OS" options): `hostname`,
`setup_network_prefix`, `setup_network_password`, `setup_timeout_minutes`,
`reset_button_gpio` (-1: none), `mqtt_uri`, `telemetry_seconds`. On Arduino
that is the only way to set them.

`version()` is the OS's version, `firmware_version()` the product's,
`port_name()` `"esp-idf"`, `"arduino-esp32"` or `"host"`. `device_id()`,
`product()` and `hardware_revision()` come from the factory data (empty on a
board that was never provisioned); `connected()` says whether the board is on
the broker.

## Commands

```cpp
bool display_command(const sysmaker::Command &command)
{
    const sysmaker::Json json = command.json();     // {} when it isn't an object
    if (json.has("power")) set_power(json["power"].as_bool());
    set_brightness(json["brightness"].as_int(32));
    sysmaker::state::changed();
    return true;                                     // false: "unknown command"
}
```

- A command comes from the portal (`cmd/<name>`; `retained` when it is the
  broker's kept copy, the wanted state, on every connect), a paired phone
  (`Source::Bluetooth`) or the device itself (`run_command`, `Source::Local`,
  e.g. from a button). All take the same path, with the same JSON payload.
- `on_other_commands(handler)` gets every command without a handler of its own.
- The OS's own commands (`firmware`, `config`, `restart`, `crash`,
  `bluetooth_forget`, `identify`) never reach the handlers; the first five
  only ever run from the portal.
- Handlers run on the task the command came in on: be quick, or hand slow
  work to `sysmaker::timer::after(0, ...)`.

## State

The device's state is one JSON object: every key `state::set` keeps, then
what `state::on_report` hooks add, plus `"ts"`. It goes on the retained
`state` topic after every connect and whenever it changes, into every
`online` event, and to paired phones.

```cpp
sysmaker::Json display = sysmaker::Json::object();
display.set("power", true).set("brightness", 32);
sysmaker::state::set("display", display);           // and publishes it

sysmaker::state::on_report([](sysmaker::Json &state) {   // or, filled on demand:
    state.set("display", current_display());
});
sysmaker::state::changed();                          // safe from any task
```

## Events, telemetry, the log

```cpp
sysmaker::events::raise("door.opened", "The door opened", data);   // never blocks
sysmaker::events::raise_after_restart("update.applied");           // kept over a restart

sysmaker::telemetry::add("lux", [] { return sysmaker::Json(read_lux()); });
sysmaker::telemetry::add("mode", [] { return sysmaker::Json(mode_name()); });   // an enum's value

sysmaker::log::info("leds", "pattern %s", name);
sysmaker::log::report(sysmaker::LogLevel::Info, "power", "current (mA)", milliamps);
```

- Events go on `events` as `{"type","ts","message","data"}`; offline they wait
  in the outbox. The portal turns codes it doesn't know into new message
  types (format 2 manifests declare them).
- Telemetry fields are sent on the board's timer next to the OS's (`uptime`,
  `rssi`, `heap`, `heap_min`, `psram`, `temperature`), only those the portal
  asks for (`telemetry::wanted(field)`); a null `Json` skips one this time.
  At most 26 of the device's own.
- Log lines go to the serial port and, at or above the level the portal sets,
  to its debug log (60 lines a minute at most).

## Settings

```cpp
sysmaker::Settings display("display");          // an NVS namespace (1-15 characters)
const uint8_t brightness = display.get_u8("brightness", 32);
display.set_u8("brightness", 64);
```

Typed as NVS is (a key written with `set_u8` is read with `get_u8`), so a
namespace a 1.x device wrote with NVS itself keeps working. The OS's own
namespaces (`board_config`, `events`, `factory_wifi`, `nimble_bond`, ...)
can't be used, and a name over 15 characters is refused. Every call reads or
writes storage right away, from any task.

## Hardware

```cpp
using namespace sysmaker::hw;
gpio::output(4, true);
Pwm dimmer;   dimmer.begin(5, 5000, 10);  dimmer.write(0.25f);
Pwm servo;    servo.begin(6, 50, 14);     servo.write_us(1500);
int mv = adc::read_mv(1);
I2c bus;      bus.begin(8, 9);  uint8_t reg = 0x00, id;  bus.write_read(0x76, &reg, 1, &id, 1);
LedStrip strip;  strip.begin(48, 104);  strip.fill(255, 120, 0);  strip.brightness(32);  strip.show();
static Button button(7);  button.on_click(toggle).on_long_press(reset, 3000);
```

Pins are the chip's GPIO numbers. A call the pin or the port can't do returns
false (or -1) and logs why. Buttons are polled every 10 ms on the app task
with a 30 ms debounce; their callbacks run there too. Don't use the OS's
reset button pin (GPIO 0, BOOT, by default).

## Timers and restarts

```cpp
sysmaker::timer::Id id = sysmaker::timer::every(1000, tick);   // on the app task
sysmaker::timer::after(0, slow_work);                           // as soon as it can
sysmaker::timer::cancel(id);
sysmaker::restart("new layout");   // tells the portal (offline.restart), then restarts
```

## 1.x's API

`sysmaker/app.h` (`sysmaker::App` and its hooks), `sysmaker/events.h`
(`event_raise`, `event_json`, `board_time`) and `sysmaker/debug_log.h`
(`debug_report`) are still there on ESP-IDF, as a thin layer over this API
(`components/sysmaker_os/compat/compat.cpp`). They use cJSON and ESP-IDF
types, so they stay ESP-IDF only; new code should use this API.

| 1.x | 2.0 |
| --- | --- |
| `App::command(name, payload, retained)` | `on_command(name, handler)` / `on_other_commands(handler)` |
| `App::identify` | `on_identify(fn)` |
| `App::status(cJSON *data)` + `state_changed()` | `state::set(key, value)` or `state::on_report(fill)` + `state::changed()` |
| `App::telemetry_fields` + `App::telemetry(t, wanted)` | `telemetry::add(field, read)` (`telemetry::on_collect` for the rest) |
| `App::page(rows)`, `App::start`, `App::name`, `App::manifest` | the same fields of `Device` |
| `event_raise(code, message, cJSON *data)` | `events::raise(code, message, Json data)` |
| `debug_report(level, tag, message, value)` | `log::report(level, tag, message, value)` |
| (none: `restart_board` was internal) | `restart(reason)` |
| NVS calls of its own | `Settings` |
