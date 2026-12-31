# SysMaker OS on Linux (or macOS): the unit tests and the simulator.
#
#   cmake -S ports/host -B build-host && cmake --build build-host -j
#   build-host/sysmaker-tests          (or ports/host/run_tests.sh)
#   build-host/sysmaker-sim --help
#
# Needs a C++17 compiler, CMake 3.16+, OpenSSL 3 (libssl-dev) and pthreads.
cmake_minimum_required(VERSION 3.16)
project(sysmaker_host C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif()

get_filename_component(SYSMAKER_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
file(READ "${SYSMAKER_ROOT}/VERSION" SYSMAKER_OS_VERSION)
string(STRIP "${SYSMAKER_OS_VERSION}" SYSMAKER_OS_VERSION)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SYSMAKER_ROOT}/VERSION")

find_package(OpenSSL 3 REQUIRED)
find_package(Threads REQUIRED)

option(SYSMAKER_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

# The portable core, the host port and cJSON: one library.
file(GLOB sysmaker_core_srcs CONFIGURE_DEPENDS "${SYSMAKER_ROOT}/src/core/*.cpp")
file(GLOB sysmaker_host_srcs CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/host_*.cpp")
add_library(sysmaker_host STATIC ${sysmaker_core_srcs} ${sysmaker_host_srcs} third_party/cjson/cJSON.c)
target_include_directories(sysmaker_host PUBLIC
    "${SYSMAKER_ROOT}/src"
    "${CMAKE_CURRENT_LIST_DIR}"
    "${CMAKE_CURRENT_LIST_DIR}/third_party/cjson")
target_compile_definitions(sysmaker_host PUBLIC SYSMAKER_OS_VERSION="${SYSMAKER_OS_VERSION}")
target_compile_options(sysmaker_host PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Werror>)
target_link_libraries(sysmaker_host PUBLIC OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
if(SYSMAKER_SANITIZE)
    target_compile_options(sysmaker_host PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(sysmaker_host PUBLIC -fsanitize=address,undefined)
endif()

# The unit tests.
file(GLOB sysmaker_test_srcs CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/tests/*.cpp")
add_executable(sysmaker-tests ${sysmaker_test_srcs})
target_compile_definitions(sysmaker-tests PRIVATE SYSMAKER_ROOT="${SYSMAKER_ROOT}")
target_compile_options(sysmaker-tests PRIVATE -Wall -Wextra -Werror)
target_link_libraries(sysmaker-tests PRIVATE sysmaker_host)

enable_testing()
add_test(NAME sysmaker-tests COMMAND sysmaker-tests)

# The simulator: a board on this computer.
add_executable(sysmaker-sim simulator/main.cpp)
target_compile_options(sysmaker-sim PRIVATE -Wall -Wextra -Werror)
target_link_libraries(sysmaker-sim PRIVATE sysmaker_host)
