# The smallest SysMaker device: SysMaker OS with no hooks. It builds the OS on
# its own (a check that the OS needs nothing from a device), and is the
# starting point for a new device's repository (README.md, "A new device").
cmake_minimum_required(VERSION 3.22)

# In a device repository: "${CMAKE_CURRENT_LIST_DIR}/sysmaker-os/components" and
# "sysmaker-os/sdkconfig.defaults".
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")
set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/../../sdkconfig.defaults;${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(sysmaker-blank)
