// ESP-IDF port: the MQTT client (espressif/mqtt) with the board's client
// certificate. The link logic (topics, outbox use, restarts) is core/link.cpp.
#include "port_esp/esp_port.h"

#if defined(ESP_PLATFORM)

#include "esp_log.h"
#include "mqtt_client.h"

namespace sysmaker::esp {

namespace {

constexpr const char *TAG = "mqtt";

class EspMqtt : public port::Mqtt {
public:
    bool start(const port::MqttConfig &config, port::MqttEvents *events) override
    {
        if (client_ != nullptr) {
            return true;
        }
        config_ = config;  // the client keeps pointers into these strings, and the PEM texts' own
        events_ = events;

        esp_mqtt_client_config_t c = {};
        c.broker.address.uri = config_.uri.c_str();
        c.broker.verification.certificate = config_.ca_pem;
        c.credentials.client_id = config_.client_id.c_str();
        c.credentials.authentication.certificate = config_.certificate_pem;
        c.credentials.authentication.key = config_.key_pem;
        c.session.keepalive = config_.keepalive_s;
        c.session.last_will.topic = config_.will_topic.c_str();
        c.session.last_will.msg = config_.will_payload.c_str();
        c.session.last_will.msg_len = static_cast<int>(config_.will_payload.size());
        c.session.last_will.qos = config_.will_qos;
        c.session.last_will.retain = config_.will_retain ? 1 : 0;
        c.network.reconnect_timeout_ms = config_.reconnect_ms;
        c.task.stack_size = static_cast<int>(config_.task_stack);
        c.outbox.limit = config_.outbox_limit;
        c.buffer.size = config_.buffer_size;

        client_ = esp_mqtt_client_init(&c);
        if (client_ == nullptr) {
            return false;
        }
        esp_mqtt_client_register_event(client_, MQTT_EVENT_ANY, on_event, this);
        return esp_mqtt_client_start(client_) == ESP_OK;
    }

    int enqueue(const std::string &topic, std::string_view payload, int qos, bool retain) override
    {
        return esp_mqtt_client_enqueue(client_, topic.c_str(), payload.data(), static_cast<int>(payload.size()), qos,
                                       retain ? 1 : 0, true);
    }

    int publish(const std::string &topic, std::string_view payload, int qos, bool retain) override
    {
        return esp_mqtt_client_publish(client_, topic.c_str(), payload.data(), static_cast<int>(payload.size()), qos,
                                       retain ? 1 : 0);
    }

    void subscribe(const std::string &topic, int qos) override
    {
        esp_mqtt_client_subscribe(client_, topic.c_str(), qos);
    }

    void disconnect() override
    {
        if (client_ != nullptr) {
            esp_mqtt_client_disconnect(client_);
        }
    }

private:
    static void on_event(void *arg, esp_event_base_t, int32_t id, void *data)
    {
        auto *self = static_cast<EspMqtt *>(arg);
        const auto *event = static_cast<esp_mqtt_event_handle_t>(data);
        switch (static_cast<esp_mqtt_event_id_t>(id)) {
        case MQTT_EVENT_BEFORE_CONNECT:
            if (!self->task_known_) {
                self->task_known_ = true;
                self->events_->on_client_task();
            }
            break;
        case MQTT_EVENT_CONNECTED:
            self->events_->on_connected();
            break;
        case MQTT_EVENT_DISCONNECTED:
            self->events_->on_disconnected();
            break;
        case MQTT_EVENT_PUBLISHED:
            self->events_->on_published(event->msg_id);
            break;
        case MQTT_EVENT_DATA:
            // A message split over several events is not one of ours.
            if (event->current_data_offset != 0 || event->data_len != event->total_data_len) {
                break;
            }
            self->events_->on_message(std::string_view(event->topic, event->topic_len),
                                      std::string_view(event->data, event->data_len), event->retain);
            break;
        case MQTT_EVENT_ERROR:
            if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
                const esp_err_t err = event->error_handle->esp_tls_last_esp_err;
                ESP_LOGW(TAG, "connection failed: %s (TLS 0x%x)", esp_err_to_name(err),
                         event->error_handle->esp_tls_stack_err);
                self->events_->on_error(err != ESP_OK ? esp_err_to_name(err) : "", 0);
            } else if (event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
                self->events_->on_error("", event->error_handle->connect_return_code);
            }
            break;
        default:
            break;
        }
    }

    esp_mqtt_client_handle_t client_ = nullptr;
    port::MqttConfig config_;
    port::MqttEvents *events_ = nullptr;
    bool task_known_ = false;
};

}  // namespace

port::Mqtt *mqtt()
{
    static EspMqtt mqtt;
    return &mqtt;
}

}  // namespace sysmaker::esp

#endif  // ESP_PLATFORM
