// sysmaker::Json over cJSON (json.h).
#include "sysmaker/json.h"

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>

#include "core/json_access.h"

namespace sysmaker {

namespace {

cJSON *as_node(void *node)
{
    return static_cast<cJSON *>(node);
}

std::string text_of(cJSON *node)
{
    if (node == nullptr) {
        return "null";
    }
    char *text = cJSON_PrintUnformatted(node);
    std::string out = text != nullptr ? text : "null";
    cJSON_free(text);
    return out;
}

}  // namespace

cJSON *JsonAccess::take(Json &json)
{
    cJSON *node = static_cast<cJSON *>(json.node_);
    if (node == nullptr) {
        return cJSON_CreateNull();
    }
    if (!json.owned_) {
        return cJSON_Duplicate(node, true);
    }
    json.node_ = nullptr;
    return node;
}

// --- JsonView --------------------------------------------------------------------

JsonType JsonView::type() const
{
    const cJSON *node = as_node(node_);
    if (node == nullptr || cJSON_IsNull(node) || cJSON_IsInvalid(node)) {
        return JsonType::Null;
    }
    if (cJSON_IsBool(node)) {
        return JsonType::Bool;
    }
    if (cJSON_IsNumber(node)) {
        return JsonType::Number;
    }
    if (cJSON_IsString(node) || cJSON_IsRaw(node)) {
        return JsonType::String;
    }
    if (cJSON_IsArray(node)) {
        return JsonType::Array;
    }
    return JsonType::Object;
}

bool JsonView::as_bool(bool fallback) const
{
    const cJSON *node = as_node(node_);
    return cJSON_IsBool(node) ? cJSON_IsTrue(node) != 0 : fallback;
}

int JsonView::as_int(int fallback) const
{
    const cJSON *node = as_node(node_);
    if (!cJSON_IsNumber(node) || std::isnan(node->valuedouble)) {
        return fallback;
    }
    // cJSON's own valueint: saturated, truncated toward zero.
    return node->valueint;
}

int64_t JsonView::as_int64(int64_t fallback) const
{
    const cJSON *node = as_node(node_);
    if (!cJSON_IsNumber(node) || std::isnan(node->valuedouble)) {
        return fallback;
    }
    const double value = node->valuedouble;
    if (value >= 9.2e18) {
        return std::numeric_limits<int64_t>::max();
    }
    if (value <= -9.2e18) {
        return std::numeric_limits<int64_t>::min();
    }
    return static_cast<int64_t>(value);
}

double JsonView::as_double(double fallback) const
{
    const cJSON *node = as_node(node_);
    return cJSON_IsNumber(node) ? node->valuedouble : fallback;
}

std::string JsonView::as_string(std::string_view fallback) const
{
    const cJSON *node = as_node(node_);
    if (cJSON_IsString(node) && node->valuestring != nullptr) {
        return node->valuestring;
    }
    return std::string(fallback);
}

std::string_view JsonView::string_view() const
{
    const cJSON *node = as_node(node_);
    return cJSON_IsString(node) && node->valuestring != nullptr ? std::string_view(node->valuestring) : std::string_view();
}

JsonView JsonView::operator[](std::string_view key) const
{
    const cJSON *node = as_node(node_);
    if (!cJSON_IsObject(node)) {
        return JsonView();
    }
    for (cJSON *child = node->child; child != nullptr; child = child->next) {
        if (child->string != nullptr && key == child->string) {
            return JsonView(child);
        }
    }
    return JsonView();
}

JsonView JsonView::operator[](size_t index) const
{
    const cJSON *node = as_node(node_);
    if (!cJSON_IsArray(node) && !cJSON_IsObject(node)) {
        return JsonView();
    }
    cJSON *child = node->child;
    for (size_t i = 0; child != nullptr && i < index; i++) {
        child = child->next;
    }
    return JsonView(child);
}

bool JsonView::has(std::string_view key) const
{
    return (*this)[key].exists();
}

size_t JsonView::size() const
{
    const cJSON *node = as_node(node_);
    if (!cJSON_IsArray(node) && !cJSON_IsObject(node)) {
        return 0;
    }
    size_t count = 0;
    for (const cJSON *child = node->child; child != nullptr; child = child->next) {
        count++;
    }
    return count;
}

std::string_view JsonView::key() const
{
    const cJSON *node = as_node(node_);
    return node != nullptr && node->string != nullptr ? std::string_view(node->string) : std::string_view();
}

std::string JsonView::dump() const
{
    return text_of(as_node(node_));
}

Json JsonView::copy() const
{
    cJSON *node = as_node(node_);
    return node != nullptr ? JsonAccess::adopt(cJSON_Duplicate(node, true)) : Json();
}

JsonView::Iterator &JsonView::Iterator::operator++()
{
    node_ = node_ != nullptr ? static_cast<void *>(as_node(node_)->next) : nullptr;
    return *this;
}

JsonView::Iterator JsonView::begin() const
{
    const cJSON *node = as_node(node_);
    if (!cJSON_IsArray(node) && !cJSON_IsObject(node)) {
        return Iterator(nullptr);
    }
    return Iterator(node->child);
}

// --- Json -------------------------------------------------------------------------

Json::Json() : node_(nullptr), owned_(true) {}
Json::Json(bool value) : node_(cJSON_CreateBool(value ? 1 : 0)) {}
Json::Json(int value) : node_(cJSON_CreateNumber(value)) {}
Json::Json(unsigned value) : node_(cJSON_CreateNumber(value)) {}
Json::Json(long value) : node_(cJSON_CreateNumber(static_cast<double>(value))) {}
Json::Json(unsigned long value) : node_(cJSON_CreateNumber(static_cast<double>(value))) {}
Json::Json(long long value) : node_(cJSON_CreateNumber(static_cast<double>(value))) {}
Json::Json(unsigned long long value) : node_(cJSON_CreateNumber(static_cast<double>(value))) {}
Json::Json(double value) : node_(cJSON_CreateNumber(value)) {}
Json::Json(const char *text) : node_(text != nullptr ? cJSON_CreateString(text) : nullptr) {}
Json::Json(std::string_view text) : node_(cJSON_CreateString(std::string(text).c_str())) {}

Json Json::object()
{
    return JsonAccess::adopt(cJSON_CreateObject());
}

Json Json::array()
{
    return JsonAccess::adopt(cJSON_CreateArray());
}

Json Json::parse(std::string_view text)
{
    Json out;
    parse(text, out);
    return out;
}

bool Json::parse(std::string_view text, Json &out)
{
    cJSON *node = text.empty() ? nullptr : cJSON_ParseWithLength(text.data(), text.size());
    out = node != nullptr ? JsonAccess::adopt(node) : Json();
    return node != nullptr;
}

Json::Json(const Json &other) : node_(nullptr), owned_(true)
{
    if (other.node_ != nullptr) {
        node_ = cJSON_Duplicate(as_node(other.node_), true);
    }
}

Json &Json::operator=(const Json &other)
{
    if (this != &other) {
        cJSON *copy = other.node_ != nullptr ? cJSON_Duplicate(as_node(other.node_), true) : nullptr;
        release();
        node_ = copy;
        owned_ = true;
    }
    return *this;
}

Json::Json(Json &&other) noexcept : node_(other.node_), owned_(other.owned_)
{
    other.node_ = nullptr;
    other.owned_ = true;
}

Json &Json::operator=(Json &&other) noexcept
{
    if (this != &other) {
        release();
        node_ = other.node_;
        owned_ = other.owned_;
        other.node_ = nullptr;
        other.owned_ = true;
    }
    return *this;
}

Json::~Json()
{
    release();
}

void Json::release()
{
    if (owned_ && node_ != nullptr) {
        cJSON_Delete(as_node(node_));
    }
    node_ = nullptr;
}

Json &Json::set(std::string_view key, Json value)
{
    cJSON *node = as_node(node_);
    if (!cJSON_IsObject(node)) {
        if (!owned_) {
            return *this;  // a lent value that isn't an object stays as it is
        }
        release();
        node_ = node = cJSON_CreateObject();
        owned_ = true;
    }
    const std::string name(key);
    cJSON *item = JsonAccess::take(value);
    if (cJSON_GetObjectItemCaseSensitive(node, name.c_str()) != nullptr) {
        cJSON_ReplaceItemInObjectCaseSensitive(node, name.c_str(), item);
    } else {
        cJSON_AddItemToObject(node, name.c_str(), item);
    }
    return *this;
}

Json &Json::push(Json value)
{
    cJSON *node = as_node(node_);
    if (!cJSON_IsArray(node)) {
        if (!owned_) {
            return *this;
        }
        release();
        node_ = node = cJSON_CreateArray();
        owned_ = true;
    }
    cJSON_AddItemToArray(node, JsonAccess::take(value));
    return *this;
}

bool Json::remove(std::string_view key)
{
    cJSON *node = as_node(node_);
    if (!cJSON_IsObject(node)) {
        return false;
    }
    const std::string name(key);
    cJSON *item = cJSON_DetachItemFromObjectCaseSensitive(node, name.c_str());
    cJSON_Delete(item);
    return item != nullptr;
}

}  // namespace sysmaker
