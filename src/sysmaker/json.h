#pragma once

// sysmaker::Json: a JSON value, the way SysMaker OS and a product's code hand
// each other commands, state, events and telemetry. sysmaker::JsonView reads
// one without owning it.
//
//   sysmaker::Json state = sysmaker::Json::object();
//   state.set("power", true).set("brightness", 32);
//   state.dump();                                  // {"power":true,"brightness":32}
//
//   const sysmaker::Json payload = sysmaker::Json::parse(R"({"leds":[1,2]})");
//   for (const sysmaker::JsonView led : payload["leds"]) { led.as_int(0); }
//   payload["missing"]["deeper"].as_int(7);        // 7: a missing value reads as null
//
// Reading never fails: a value of another type (or none) gives the fallback.
// The OS keeps JSON in cJSON internally, but nothing here depends on it.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace sysmaker {

class Json;

enum class JsonType : uint8_t { Null, Bool, Number, String, Array, Object };

// A value inside a Json, or nothing (a null view). Valid while that Json is.
class JsonView {
public:
    JsonView() = default;

    JsonType type() const;
    bool is_null() const { return type() == JsonType::Null; }
    bool is_bool() const { return type() == JsonType::Bool; }
    bool is_number() const { return type() == JsonType::Number; }
    bool is_string() const { return type() == JsonType::String; }
    bool is_array() const { return type() == JsonType::Array; }
    bool is_object() const { return type() == JsonType::Object; }
    // Whether there is a value here at all (a JSON null counts).
    bool exists() const { return node_ != nullptr; }

    bool as_bool(bool fallback = false) const;
    int as_int(int fallback = 0) const;
    int64_t as_int64(int64_t fallback = 0) const;
    double as_double(double fallback = 0) const;
    std::string as_string(std::string_view fallback = {}) const;
    // The text of a string value without copying; empty for anything else.
    std::string_view string_view() const;

    // Objects: the member called `key`; arrays: the item at `index`.
    JsonView operator[](std::string_view key) const;
    JsonView operator[](size_t index) const;
    JsonView operator[](int index) const { return (*this)[static_cast<size_t>(index < 0 ? 0 : index)]; }
    JsonView operator[](const char *key) const { return (*this)[std::string_view(key)]; }
    bool has(std::string_view key) const;
    // Members of an object, items of an array, else 0.
    size_t size() const;
    // An item's name when it is an object's member, else "".
    std::string_view key() const;

    // Compact JSON text ("null" for a null view).
    std::string dump() const;
    // An owned copy.
    Json copy() const;

    class Iterator {
    public:
        explicit Iterator(void *node) : node_(node) {}
        JsonView operator*() const { return JsonView(node_); }
        Iterator &operator++();
        bool operator!=(const Iterator &other) const { return node_ != other.node_; }

    private:
        void *node_;
    };
    // The members of an object or the items of an array, in order.
    Iterator begin() const;
    Iterator end() const { return Iterator(nullptr); }

private:
    friend class Json;
    friend struct JsonAccess;
    explicit JsonView(void *node) : node_(node) {}
    void *node_ = nullptr;
};

// An owned JSON value (or one the OS lends to a hook, which the hook may
// change but not keep).
class Json {
public:
    Json();  // null
    Json(std::nullptr_t) : Json() {}
    Json(bool value);
    Json(int value);
    Json(unsigned value);
    Json(long value);
    Json(unsigned long value);
    Json(long long value);
    Json(unsigned long long value);
    Json(float value) : Json(static_cast<double>(value)) {}
    Json(double value);
    Json(const char *text);
    Json(std::string_view text);
    Json(const std::string &text) : Json(std::string_view(text)) {}

    static Json object();
    static Json array();
    // The value the text holds; a null Json when it isn't JSON.
    static Json parse(std::string_view text);
    // The same, saying whether the text was JSON.
    static bool parse(std::string_view text, Json &out);

    Json(const Json &other);
    Json &operator=(const Json &other);
    Json(Json &&other) noexcept;
    Json &operator=(Json &&other) noexcept;
    ~Json();

    // Reading, as JsonView.
    JsonView view() const { return JsonView(node_); }
    operator JsonView() const { return view(); }
    JsonType type() const { return view().type(); }
    bool is_null() const { return view().is_null(); }
    bool is_bool() const { return view().is_bool(); }
    bool is_number() const { return view().is_number(); }
    bool is_string() const { return view().is_string(); }
    bool is_array() const { return view().is_array(); }
    bool is_object() const { return view().is_object(); }
    bool as_bool(bool fallback = false) const { return view().as_bool(fallback); }
    int as_int(int fallback = 0) const { return view().as_int(fallback); }
    int64_t as_int64(int64_t fallback = 0) const { return view().as_int64(fallback); }
    double as_double(double fallback = 0) const { return view().as_double(fallback); }
    std::string as_string(std::string_view fallback = {}) const { return view().as_string(fallback); }
    JsonView operator[](std::string_view key) const { return view()[key]; }
    JsonView operator[](const char *key) const { return view()[key]; }
    JsonView operator[](size_t index) const { return view()[index]; }
    JsonView operator[](int index) const { return view()[index]; }
    bool has(std::string_view key) const { return view().has(key); }
    size_t size() const { return view().size(); }
    JsonView::Iterator begin() const { return view().begin(); }
    JsonView::Iterator end() const { return view().end(); }
    std::string dump() const { return view().dump(); }

    // Writing. On an object, set() adds or replaces `key`; on anything else
    // it first turns the value into an empty object. push() does the same for
    // arrays. Both return *this, so calls chain.
    Json &set(std::string_view key, Json value);
    Json &push(Json value);
    bool remove(std::string_view key);

private:
    friend struct JsonAccess;
    Json(void *node, bool owned) : node_(node), owned_(owned) {}
    void release();
    void *node_;
    bool owned_ = true;
};

}  // namespace sysmaker
