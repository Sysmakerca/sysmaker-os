// The host tests: ports/host/run_tests.sh builds and runs them.
#include <algorithm>
#include <cstdlib>

#include "host_port.h"
#include "test.h"

namespace test {

namespace {
int s_failures = 0;
int s_failed_cases = 0;
bool s_case_failed = false;
}  // namespace

std::vector<Case> &cases()
{
    static std::vector<Case> all;
    return all;
}

void fail(const char *file, int line, const std::string &what)
{
    std::cout << "    FAIL " << file << ":" << line << ": " << what << "\n";
    s_failures++;
    s_case_failed = true;
}

}  // namespace test

int main(int argc, char **argv)
{
    sysmaker::host::config().quiet = getenv("SYSMAKER_TEST_LOG") == nullptr;
    // Before anything reads it (the core keeps the running firmware's facts).
    sysmaker::host::config().firmware_version = "0.12.0";
    std::vector<test::Case> all = test::cases();
    std::sort(all.begin(), all.end(), [](const test::Case &a, const test::Case &b) { return a.name < b.name; });
    const std::string only = argc > 1 ? argv[1] : "";
    int ran = 0;
    for (const test::Case &c : all) {
        if (!only.empty() && c.name.find(only) == std::string::npos) {
            continue;
        }
        test::s_case_failed = false;
        std::cout << c.name << "\n";
        c.run();
        ran++;
        if (test::s_case_failed) {
            test::s_failed_cases++;
            for (const std::string &line : sysmaker::host::log_lines()) {
                std::cout << "      | " << line << "\n";
            }
        }
        sysmaker::host::clear_log_lines();
    }
    std::cout << "\n" << ran << " tests, " << test::s_failed_cases << " failed";
    if (test::s_failures > 0) {
        std::cout << " (" << test::s_failures << " failed checks)";
    }
    std::cout << "\n";
    std::cout.flush();
    // The OS's tasks are still running: leave without waiting for them.
    std::_Exit(test::s_failed_cases == 0 ? 0 : 1);
}
