#pragma once

// A small test runner: TEST(name) { CHECK(...); CHECK_EQ(a, b); }. Tests run
// in name order (the full-start tests are named so they come last: the OS
// starts once per process).

#include <chrono>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace test {

struct Case {
    std::string name;
    void (*run)();
};

std::vector<Case> &cases();
void fail(const char *file, int line, const std::string &what);

struct Register {
    Register(const char *name, void (*run)()) { cases().push_back({name, run}); }
};

// Waits up to `ms` for `done` to turn true.
inline bool wait_until(const std::function<bool()> &done, int ms = 3000)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until) {
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return done();
}

}  // namespace test

#define TEST(name)                                              \
    static void test_##name();                                  \
    static test::Register register_##name(#name, test_##name); \
    static void test_##name()

#define CHECK(condition)                                    \
    do {                                                    \
        if (!(condition)) {                                 \
            test::fail(__FILE__, __LINE__, #condition);     \
        }                                                   \
    } while (0)

#define CHECK_EQ(a, b)                                                                  \
    do {                                                                                \
        const auto check_a = (a);                                                       \
        const auto check_b = (b);                                                       \
        if (!(check_a == check_b)) {                                                    \
            std::ostringstream check_text;                                              \
            check_text << #a " == " #b "\n      got: " << check_a << "\n wanted: " << check_b; \
            test::fail(__FILE__, __LINE__, check_text.str());                           \
        }                                                                               \
    } while (0)
