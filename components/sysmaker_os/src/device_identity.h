#pragma once

#include <string>

// What the factory wrote to this board: the "fctry" NVS partition, which only
// tools/provision.sh writes. A board that was never provisioned has no device
// ID, so it can't reach the platform.
struct DeviceIdentity {
    std::string device_id;          // "HN-000001-4", empty when not provisioned
    std::string product;            // "HN"
    std::string hardware_revision;  // "rev 1"
    std::string channel;            // as provisioned; the platform decides the channel now
    // The board's MQTT client certificate and private key (PEM), from the
    // SysMaker Device CA. Empty on boards provisioned before MQTT.
    std::string mqtt_certificate;
    std::string mqtt_key;

    bool provisioned() const { return !device_id.empty(); }
    bool has_mqtt_credentials() const { return provisioned() && !mqtt_certificate.empty() && !mqtt_key.empty(); }
};

// Reads the factory data. Call once, after nvs_flash_init() and before
// anything uses identity().
void identity_load();

const DeviceIdentity &identity();
