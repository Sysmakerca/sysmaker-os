# SysMaker OS as an ESP-IDF component. A device project adds it with
#   set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/sysmaker-os/components")
# (sysmaker-os being this repository as a git submodule); see README.md.
idf_component_register(
    SRCS "src/sysmaker_os.cpp" "src/bluetooth.cpp" "src/board_config.cpp" "src/captive_dns.cpp" "src/claim.cpp"
         "src/commands.cpp" "src/crash_report.cpp" "src/debug_log.cpp" "src/device_identity.cpp"
         "src/device_info.cpp" "src/events.cpp" "src/factory_wifi.cpp" "src/mqtt_link.cpp" "src/net.cpp"
         "src/ota.cpp" "src/portal.cpp" "src/web.cpp" "src/web_util.cpp"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES esp_event esp_system freertos log
    PRIV_REQUIRES app_update bt esp_app_format esp_driver_gpio esp_driver_tsens esp_http_client
                  esp_http_server esp_https_ota esp_netif esp_partition esp_timer esp_wifi espcoredump
                  lwip mbedtls nvs_flash
    # The SysMaker Device CA: the only CA trusted for the MQTT broker.
    EMBED_TXTFILES "certs/sysmaker-device-ca.pem")

# The OS version (../../VERSION), reported to the portal next to the device's own.
file(READ "${CMAKE_CURRENT_LIST_DIR}/../../VERSION" sysmaker_os_version)
string(STRIP "${sysmaker_os_version}" sysmaker_os_version)
target_compile_definitions(${COMPONENT_LIB} PRIVATE SYSMAKER_OS_VERSION="${sysmaker_os_version}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../../VERSION")

# crash_report.cpp wraps the panic handler to note when the board crashed.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
