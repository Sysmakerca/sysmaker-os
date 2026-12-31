# SysMaker OS's build helpers for a device project (ESP-IDF includes this file
# in every project that has the sysmaker_os component).
set_property(GLOBAL PROPERTY SYSMAKER_OS_COMPONENT_DIR "${CMAKE_CURRENT_LIST_DIR}")

# sysmaker_manifest(<file>)
#
# Builds the device's manifest (what it does: its commands and their fields,
# the state it reports, its telemetry fields and the SysMaker app's controls;
# README.md, "The manifest") into the component that calls it, after its
# idf_component_register(), e.g. in main/CMakeLists.txt:
#   sysmaker_manifest(manifest.json)
# manifest.py checks it and minifies it at build time; a manifest that isn't
# JSON, or isn't format 1 or 2, or is larger than 16 KB stops the build. The
# device then hands it to the OS:
#   extern const char kManifest[] asm("_binary_sysmaker_manifest_json_start");
#   app.manifest = kManifest;
function(sysmaker_manifest file)
    get_property(os_dir GLOBAL PROPERTY SYSMAKER_OS_COMPONENT_DIR)
    idf_build_get_property(python PYTHON)
    get_filename_component(source "${file}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    set(output "${CMAKE_CURRENT_BINARY_DIR}/sysmaker_manifest.json")
    add_custom_command(
        OUTPUT "${output}"
        COMMAND "${python}" "${os_dir}/manifest.py" "${source}" "${output}"
        DEPENDS "${source}" "${os_dir}/manifest.py"
        COMMENT "Checking the SysMaker manifest ${file}"
        VERBATIM)
    add_custom_target(${COMPONENT_LIB}_sysmaker_manifest DEPENDS "${output}")
    target_add_binary_data(${COMPONENT_LIB} "${output}" TEXT DEPENDS ${COMPONENT_LIB}_sysmaker_manifest)
endfunction()
