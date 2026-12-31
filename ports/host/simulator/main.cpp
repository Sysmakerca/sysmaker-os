// The SysMaker simulator: a board on this computer, running SysMaker OS's
// host port with a small demo device (a lamp: an LED strip and a button).
//
//   sysmaker-sim                         not provisioned: the status page only
//   sysmaker-sim --device-id SIMU-000001-7 --cert board.crt --key board.key
//                                        a test board on the SysMaker broker
//   sysmaker-sim --broker mqtts://localhost:8883 ...   another broker
//   sysmaker-sim --serial                serial provisioning on a pseudo-terminal
//
// Its console takes: help, cmd NAME [JSON], press PIN, release PIN, pins,
// state, log on|off, restart, quit. docs/simulator.md says more.
#include <cstdio>
#include <cstring>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>

#include "host_port.h"
#include "sysmaker/sysmaker.h"

using namespace sysmaker;

namespace {

constexpr int kStripPin = 8;
constexpr size_t kLeds = 8;
constexpr int kButtonPin = 9;

// The demo's manifest (format 2).
constexpr const char *kManifest =
    R"({"manifest":2,"commands":{"light":{"label":"Light","audience":"customer","group":"user","retained":true,)"
    R"("fields":{"power":{"type":"boolean","label":"On","default":true},)"
    R"("brightness":{"type":"integer","label":"Brightness","min":1,"max":255,"default":64}}}},)"
    R"("state":{"light":{"command":"light"}},)"
    R"("app":[{"control":"toggle","command":"light","field":"power","label":"Light"},)"
    R"({"control":"slider","command":"light","field":"brightness","label":"Brightness"}]})";

struct Arguments {
    std::string device_id;
    std::string hardware = "simulator";
    std::string channel = "stable";
    std::string cert_file;
    std::string key_file;
    std::string broker;
    std::string state_file = "sysmaker-sim.json";
    std::string firmware = "0.1.0";
    int http_port = 8080;
};

void usage()
{
    std::cout << "usage: sysmaker-sim [options]\n"
                 "  --device-id ID      the board's device ID (CODE-NNNNNN-C); with --cert and --key\n"
                 "  --cert FILE         its MQTT certificate (PEM), from the SysMaker Device CA\n"
                 "  --key FILE          its private key (PEM)\n"
                 "  --hardware TEXT     its hardware revision (default \"simulator\")\n"
                 "  --broker URI        default mqtts://mqtt.sysmakerca.com:8883\n"
                 "  --http-port N       the status page's port (default 8080)\n"
                 "  --state-file FILE   where the board keeps its settings (default sysmaker-sim.json)\n"
                 "  --firmware VERSION  the firmware version it reports (default 0.1.0)\n"
                 "  --serial            serial provisioning on a pseudo-terminal while not provisioned\n"
                 "                      (tools/serial_provision.py opens the path it prints)\n"
                 "  --quiet             no log lines\n";
}

bool read_file(const std::string &path, std::string &out)
{
    FILE *file = fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    char buffer[4096];
    size_t n;
    out.clear();
    while ((n = fread(buffer, 1, sizeof buffer, file)) > 0) {
        out.append(buffer, n);
    }
    fclose(file);
    return true;
}

// --- The demo lamp ----------------------------------------------------------------

hw::LedStrip s_strip;
std::mutex s_lamp_mutex;
bool s_power = true;
int s_brightness = 64;

void show()
{
    std::lock_guard<std::mutex> lock(s_lamp_mutex);
    s_strip.fill(255, 180, 90);  // warm white
    s_strip.brightness(s_power ? static_cast<uint8_t>(s_brightness) : 0);
    s_strip.show();
    Json light = Json::object();
    light.set("power", s_power).set("brightness", s_brightness);
    state::set("light", light);
}

void save()
{
    Settings settings("lamp");
    settings.set_bool("power", s_power);
    settings.set_u8("brightness", static_cast<uint8_t>(s_brightness));
}

bool light_command(const Command &command)
{
    const Json json = command.json();
    {
        std::lock_guard<std::mutex> lock(s_lamp_mutex);
        s_power = json["power"].as_bool(s_power);
        const int brightness = json["brightness"].as_int(s_brightness);
        s_brightness = brightness < 1 ? 1 : brightness > 255 ? 255 : brightness;
    }
    save();
    show();
    return true;
}

hw::Button *s_button = nullptr;

void start_lamp()
{
    Settings settings("lamp");
    s_power = settings.get_bool("power", true);
    s_brightness = settings.get_u8("brightness", 64);
    s_strip.begin(kStripPin, kLeds);
    show();
    s_button = new hw::Button(kButtonPin);
    s_button->on_click([] {
        {
            std::lock_guard<std::mutex> lock(s_lamp_mutex);
            s_power = !s_power;
        }
        save();
        show();
        Json data = Json::object();
        data.set("power", s_power);
        events::raise("button.pressed", s_power ? "light on" : "light off", data);
    });
}

// --- The console --------------------------------------------------------------------

void print_pins()
{
    for (const host::Pin &pin : host::pins()) {
        std::cout << "  GPIO " << pin.number << ": " << (pin.output ? "output " : "input ") << (pin.level ? "high" : "low");
        if (pin.pwm_duty >= 0) {
            std::cout << ", PWM duty " << pin.pwm_duty;
        }
        std::cout << "\n";
    }
    const std::vector<uint8_t> bytes = host::strip_bytes(kStripPin);
    std::cout << "  strip on GPIO " << kStripPin << ":";
    for (size_t i = 0; i + 2 < bytes.size(); i += 3) {
        char rgb[16];
        snprintf(rgb, sizeof rgb, " #%02x%02x%02x", bytes[i + 1], bytes[i], bytes[i + 2]);  // GRB on the wire
        std::cout << rgb;
    }
    std::cout << "\n";
}

void console()
{
    std::string line;
    std::cout << "Type help for the console's commands.\n";
    while (std::getline(std::cin, line)) {
        std::istringstream words(line);
        std::string word;
        words >> word;
        if (word.empty()) {
            continue;
        }
        if (word == "help") {
            std::cout << "  cmd NAME [JSON]   run a command, as if it came in (e.g. cmd light {\"power\":false})\n"
                         "  press PIN         hold a button down (the lamp's is GPIO 9)\n"
                         "  release PIN       let it go\n"
                         "  pins              the pins and the LED strip\n"
                         "  state             what the board reports\n"
                         "  log on|off        show or hide the log lines\n"
                         "  restart           restart the board (it runs again)\n"
                         "  quit              stop\n";
        } else if (word == "cmd") {
            std::string name;
            words >> name;
            std::string payload;
            std::getline(words, payload);
            const size_t start = payload.find_first_not_of(' ');
            payload = start == std::string::npos ? "" : payload.substr(start);
            std::cout << (run_command(name, payload) ? "  done\n" : "  unknown command\n");
        } else if (word == "press" || word == "release") {
            int pin = -1;
            words >> pin;
            host::set_input(pin, word == "release");  // buttons are active low
        } else if (word == "pins") {
            print_pins();
        } else if (word == "state") {
            std::cout << "  device " << (device_id().empty() ? "(not provisioned)" : device_id()) << ", "
                      << (connected() ? "connected" : "not connected") << "\n";
            std::lock_guard<std::mutex> lock(s_lamp_mutex);
            std::cout << "  light: " << (s_power ? "on" : "off") << ", brightness " << s_brightness << "\n";
        } else if (word == "log") {
            std::string on;
            words >> on;
            host::config().quiet = on == "off";
        } else if (word == "restart") {
            restart("simulator console");
        } else if (word == "quit" || word == "exit") {
            break;
        } else {
            std::cout << "  unknown; type help\n";
        }
    }
}

}  // namespace

int main(int argc, char **argv)
{
    Arguments args;
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        const auto value = [&](std::string &out) {
            if (i + 1 >= argc) {
                std::cerr << arg << " needs a value\n";
                std::exit(2);
            }
            out = argv[++i];
        };
        std::string number;
        if (arg == "--device-id") value(args.device_id);
        else if (arg == "--cert") value(args.cert_file);
        else if (arg == "--key") value(args.key_file);
        else if (arg == "--hardware") value(args.hardware);
        else if (arg == "--broker") value(args.broker);
        else if (arg == "--state-file") value(args.state_file);
        else if (arg == "--firmware") value(args.firmware);
        else if (arg == "--http-port") { value(number); args.http_port = std::atoi(number.c_str()); }
        else if (arg == "--quiet") host::config().quiet = true;
        else if (arg == "--serial") host::config().serial_pty = true;
        else if (arg == "--help" || arg == "-h") { usage(); return 0; }
        else { std::cerr << "unknown option " << arg << "\n"; usage(); return 2; }
    }

    host::Config &config = host::config();
    config.state_file = args.state_file;
    config.http_port = static_cast<uint16_t>(args.http_port);
    config.firmware_version = args.firmware;

    if (!args.device_id.empty() || !args.cert_file.empty() || !args.key_file.empty()) {
        port::FactoryData factory;
        if (args.device_id.empty() || !read_file(args.cert_file, factory.mqtt_certificate) ||
            !read_file(args.key_file, factory.mqtt_key)) {
            std::cerr << "--device-id, --cert and --key go together (and the files must be readable)\n";
            return 2;
        }
        factory.device_id = args.device_id;
        factory.product = args.device_id.substr(0, args.device_id.find('-'));
        factory.hardware_revision = args.hardware;
        factory.channel = args.channel;
        host::set_factory(factory);
    }

    on_command("light", light_command);
    on_identify([] { std::cout << "  identify: the lamp blinks\n"; });

    static Device device;
    device.name = "SysMaker simulator";
    device.manifest = kManifest;
    device.start = start_lamp;
    device.page = [](std::vector<PageRow> &rows) {
        std::lock_guard<std::mutex> lock(s_lamp_mutex);
        rows.emplace_back("Light", std::string(s_power ? "on" : "off") + ", brightness " + std::to_string(s_brightness));
    };
    device.options.mqtt_uri = args.broker;
    start(device);

    std::cout << "SysMaker simulator on SysMaker OS " << version() << ": http://localhost:" << args.http_port << "/\n";
    if (device_id().empty()) {
        std::cout << "Not provisioned: no portal. Give --device-id, --cert and --key for a test board.\n";
    }
    console();
    std::fflush(stdout);
    std::_Exit(0);
}
