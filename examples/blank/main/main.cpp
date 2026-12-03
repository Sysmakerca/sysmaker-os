// A SysMaker device with nothing of its own: Wi-Fi setup, the portal link,
// firmware updates, debug log and crash reports all come from SysMaker OS.
// A real device fills in the hooks it needs (sysmaker/app.h), e.g.:
//
//   const char *const kFields[] = {"lux", nullptr};
//   app.telemetry_fields = kFields;
//   app.telemetry = [](cJSON *t, bool (*wanted)(const char *)) {
//       if (wanted("lux")) cJSON_AddNumberToObject(t, "lux", read_lux());
//   };
//   app.command = [](std::string_view name, std::string_view payload, bool retained) {
//       return name == "beep" && (beep(), true);
//   };
//
// and tells the portal what happened with event_raise("light.night", "It got dark").
#include "sysmaker/app.h"

extern "C" void app_main(void)
{
    static sysmaker::App app;
    app.name = "SysMaker blank";
    sysmaker::start(app);
}
