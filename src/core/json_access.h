#pragma once

// Inside the OS only: a sysmaker::Json's cJSON node, and Json values made
// from cJSON nodes. The ESP-IDF compatibility layer (sysmaker/app.h) uses it
// to hand today's hooks their cJSON objects.

#include "core/json_lib.h"
#include "sysmaker/json.h"

namespace sysmaker {

struct JsonAccess {
    static cJSON *node(const Json &json) { return static_cast<cJSON *>(json.node_); }
    static cJSON *node(JsonView view) { return static_cast<cJSON *>(view.node_); }
    // Takes the node over (it is freed with the Json).
    static Json adopt(cJSON *node) { return Json(node, true); }
    // Lends the node (the Json may change it, and never frees it).
    static Json borrow(cJSON *node) { return Json(node, false); }
    // The node, now the caller's to free; the Json is left null. A borrowed
    // value is copied instead.
    static cJSON *take(Json &json);
};

}  // namespace sysmaker
