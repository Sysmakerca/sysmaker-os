# SysMaker OS as an ESP-IDF component. A device project adds it with
#   set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/sysmaker-os/components")
# (sysmaker-os being this repository as a git submodule); see README.md.
#
# The OS itself is ../../src: the portable core (src/core), the ESP-IDF port
# (src/port_esp) and the public headers (src/sysmaker). compat/ keeps
# SysMaker OS 1.x's device API (include/sysmaker/app.h, events.h, debug_log.h).
set(sysmaker_root "${CMAKE_CURRENT_LIST_DIR}/../..")
file(GLOB sysmaker_core_srcs "${sysmaker_root}/src/core/*.cpp")
file(GLOB sysmaker_port_srcs "${sysmaker_root}/src/port_esp/*.cpp")

idf_component_register(
    SRCS ${sysmaker_core_srcs} ${sysmaker_port_srcs} "compat/compat.cpp"
    INCLUDE_DIRS "include" "${sysmaker_root}/src"
    REQUIRES esp_event esp_system freertos log
    PRIV_REQUIRES app_update bt esp_adc esp_app_format esp_driver_gpio esp_driver_i2c esp_driver_ledc
                  esp_driver_rmt esp_driver_tsens esp_driver_uart esp_driver_usb_serial_jtag esp_http_client
                  esp_http_server esp_https_ota esp_netif esp_partition esp_timer esp_wifi espcoredump lwip
                  mbedtls nvs_flash)

# The OS version (../../VERSION), reported to the portal next to the device's own.
file(READ "${sysmaker_root}/VERSION" sysmaker_os_version)
string(STRIP "${sysmaker_os_version}" sysmaker_os_version)
target_compile_definitions(${COMPONENT_LIB} PRIVATE SYSMAKER_OS_VERSION="${sysmaker_os_version}"
                                                    SYSMAKER_PANIC_WRAP=1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${sysmaker_root}/VERSION")

# port_esp/esp_crash.cpp wraps the panic handler to note when the board crashed.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
