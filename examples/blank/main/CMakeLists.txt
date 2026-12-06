idf_component_register(SRCS "main.cpp" INCLUDE_DIRS ".")

# What the device does (its commands, state, telemetry and the app's controls),
# for the portal: SysMaker OS sends it on every connect. See the README's
# "The manifest".
sysmaker_manifest(manifest.json)
