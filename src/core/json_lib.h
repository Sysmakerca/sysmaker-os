#pragma once

// (Not "cjson.h": on a case-insensitive disk that name is "cJSON.h" itself.)
// The JSON library behind sysmaker::Json and the OS's messages: cJSON. On
// ESP-IDF it is the espressif/cjson component (products there may use cJSON
// too, through sysmaker/app.h); Arduino-ESP32 has the same component built
// in; the host port compiles its own copy (ports/host/third_party/cjson, MIT).
#include "cJSON.h"
