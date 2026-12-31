// A SysMaker lamp on Arduino-ESP32: an LED strip that the SysMaker app turns
// on and off and dims, and a button that toggles it. Everything else (Wi-Fi
// setup, the portal, pairing a phone, firmware updates, crash reports) is
// SysMaker OS's.
//
// Board: any ESP32-S3, ESP32-C3 or ESP32-C6 with 4 MB of flash or more.
// Tools > Partition Scheme > Custom (this folder's partitions.csv, the OS's).
// The board needs its SysMaker identity first (tools/provision.sh, or the
// platform's browser provisioning, which talks to this sketch over Serial).
//
//   arduino-cli compile --fqbn esp32:esp32:esp32s3:PartitionScheme=custom examples/Lamp
#include <SysMakerOS.h>

namespace {

constexpr int kStripPin = 8;    // the strip's data line
constexpr size_t kLeds = 12;
constexpr int kButtonPin = 9;   // to GND; GPIO 0 (BOOT) is the OS's

// What the lamp does, for the portal and the app (manifest format 2).
const char kManifest[] =
    R"({"manifest":2,"commands":{"light":{"label":"Light","audience":"customer","group":"user","retained":true,)"
    R"("fields":{"power":{"type":"boolean","label":"On","default":true},)"
    R"("brightness":{"type":"integer","label":"Brightness","min":1,"max":255,"default":64}}}},)"
    R"("state":{"light":{"command":"light"}},)"
    R"("app":[{"control":"toggle","command":"light","field":"power","label":"Light"},)"
    R"({"control":"slider","command":"light","field":"brightness","label":"Brightness"}]})";

sysmaker::hw::LedStrip strip;
sysmaker::Settings settings("lamp");
bool power = true;
int brightness = 64;

// Shows the light and tells the portal and paired phones.
void show()
{
    strip.fill(255, 180, 90);
    strip.brightness(power ? brightness : 0);
    strip.show();
    sysmaker::Json light = sysmaker::Json::object();
    light.set("power", power).set("brightness", brightness);
    sysmaker::state::set("light", light);
}

bool light_command(const sysmaker::Command &command)
{
    const sysmaker::Json json = command.json();
    power = json["power"].as_bool(power);
    brightness = constrain(json["brightness"].as_int(brightness), 1, 255);
    settings.set_bool("power", power);
    settings.set_u8("brightness", brightness);
    show();
    return true;
}

}  // namespace

void setup()
{
    sysmaker::on_command("light", light_command);
    sysmaker::on_identify([] {
        // Three quick blinks, so whoever asked can find this lamp.
        for (int i = 0; i < 3; i++) {
            strip.brightness(0);
            strip.show();
            delay(150);
            show();
            delay(150);
        }
    });

    static sysmaker::Device device;
    device.name = "SysMaker lamp";
    device.manifest = kManifest;
    device.start = [] {
        power = settings.get_bool("power", true);
        brightness = settings.get_u8("brightness", 64);
        strip.begin(kStripPin, kLeds);
        show();
        static sysmaker::hw::Button button(kButtonPin);
        button.on_click([] {
            power = !power;
            settings.set_bool("power", power);
            show();
            sysmaker::events::raise("button.pressed", power ? "light on" : "light off");
        });
    };
    device.page = [](std::vector<sysmaker::PageRow> &rows) {
        rows.emplace_back("Light", String(power ? "on" : "off").c_str());
    };
    // What menuconfig sets on ESP-IDF, e.g.:
    device.options.hostname = "sysmaker-lamp";
    sysmaker::start(device);
}

void loop()
{
    delay(1000);  // SysMaker OS runs on its own tasks
}
