// The SysMaker Device CA, the only CA trusted for the broker: the same text as
// components/sysmaker_os/certs/sysmaker-device-ca.pem (a host test checks).
#include "sysmaker/port.h"

namespace sysmaker::port {

const char *device_ca_pem()
{
    return
        "-----BEGIN CERTIFICATE-----\n"
        "MIIByDCCAW6gAwIBAgIUSkw+33Wmo6bXw+8C4o2R9HskF0AwCgYIKoZIzj0EAwIw\n"
        "MDERMA8GA1UECgwIU3lzTWFrZXIxGzAZBgNVBAMMElN5c01ha2VyIERldmljZSBD\n"
        "QTAeFw0yNjExMzAyMzEwMDdaFw00NjExMjUyMzEwMDdaMDAxETAPBgNVBAoMCFN5\n"
        "c01ha2VyMRswGQYDVQQDDBJTeXNNYWtlciBEZXZpY2UgQ0EwWTATBgcqhkjOPQIB\n"
        "BggqhkjOPQMBBwNCAARAdQb7HopoZzArlW+oIoZKQPc0VEIiRi6NI4T7Chv61k/m\n"
        "t14S0Yq4Tk2YJmxzWvx9HHkPNAlmwx+QuBUCf4a9o2YwZDAfBgNVHSMEGDAWgBSU\n"
        "ZNt1F8yiSdRoOkf5VBVnM1hEsTASBgNVHRMBAf8ECDAGAQH/AgEAMA4GA1UdDwEB\n"
        "/wQEAwIBBjAdBgNVHQ4EFgQUlGTbdRfMoknUaDpH+VQVZzNYRLEwCgYIKoZIzj0E\n"
        "AwIDSAAwRQIgT5R3i6Uw2EsRiL/d9HcUbF6v1iGTj/q67qUzbICDNBQCIQCR+n5c\n"
        "33yS+8Wuvq8xuuR1Vp7TW3JZa7tThLUSRLW7Uw==\n"
        "-----END CERTIFICATE-----\n"
        ;
}

}  // namespace sysmaker::port
