#include "mqtt_manager.h"
#include "config.h"
#include "secrets.h"
#include "ca_bundle.h"
#include "clock_sync.h"
#include "logger.h"
#include "wifi_manager.h"
#include <Arduino.h>
#include <WiFi.h>
#include <mqtt_client.h>
#include <esp_heap_caps.h>

// ── Threading model ──────────────────────────────────────────────────────────
// esp_mqtt runs its own task and calls onMqttEvent() from it. The handler only
// updates the volatile counters/flags below (and publishes "online", which
// esp_mqtt supports from its own task). It never calls logMsg(): logging,
// start/stop and the auth back-off all happen in mqttUpdate() on the loop task,
// which is also the only task that creates, stops or destroys the client.

#ifdef MODE_STATIONARY
static constexpr char MODE_STR[] = "stationary";
#else
static constexpr char MODE_STR[] = "rover";
#endif

static constexpr char STATUS_ONLINE[]  = "online";
static constexpr char STATUS_OFFLINE[] = "offline";

static esp_mqtt_client_handle_t _client = nullptr;
static char _uri[96];
static char _clientId[32];
static char _statusTopic[96];
static char _logTopic[96];

// Written by the esp_mqtt task, read by the loop task.
static volatile bool     _connected         = false;
static volatile uint32_t _connectCount      = 0;
static volatile uint32_t _disconnectCount   = 0;
static volatile uint32_t _refusedCount      = 0;
static volatile int      _refusedCode       = 0;
static volatile uint32_t _transportErrCount = 0;
static volatile int      _tlsEspErr         = 0;
static volatile int      _tlsStackErr       = 0;
static volatile int      _tlsVerifyFlags    = 0;
static volatile int      _sockErrno         = 0;
static volatile int      _ackedMsgId        = -1;

// Loop-task state.
static bool     _started        = false;   // esp_mqtt_client_start() succeeded
static bool     _suspended      = false;   // mqttPlannedDisconnect() in effect
static bool     _holdOff        = false;   // waiting until _startAfterMs
static uint32_t _startAfterMs   = 0;
static uint32_t _seenConnect    = 0;
static uint32_t _seenDisconnect = 0;
static uint32_t _seenRefused    = 0;
static uint32_t _seenTransport  = 0;
static uint32_t _lastTransportLogMs = 0;
static bool     _reportedUp     = false;   // last logged state was "Connected"

// ── esp_mqtt task ────────────────────────────────────────────────────────────
static void onMqttEvent(void* /*arg*/, esp_event_base_t /*base*/, int32_t id, void* data) {
    auto* ev = static_cast<esp_mqtt_event_handle_t>(data);
    switch ((esp_mqtt_event_id_t)id) {
        case MQTT_EVENT_CONNECTED:
            // Every (re)connect: retained "online" on the status topic (QoS 1).
            esp_mqtt_client_publish(ev->client, _statusTopic, STATUS_ONLINE, 0, 1, 1);
            _connected = true;
            _connectCount = _connectCount + 1;
            break;
        case MQTT_EVENT_DISCONNECTED:
            _connected = false;
            _disconnectCount = _disconnectCount + 1;
            break;
        case MQTT_EVENT_PUBLISHED:
            _ackedMsgId = ev->msg_id;
            break;
        case MQTT_EVENT_ERROR:
            if (ev->error_handle == nullptr) break;
            if (ev->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
                _refusedCode  = (int)ev->error_handle->connect_return_code;
                _refusedCount = _refusedCount + 1;
            } else if (ev->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
                _tlsEspErr      = ev->error_handle->esp_tls_last_esp_err;
                _tlsStackErr    = ev->error_handle->esp_tls_stack_err;
                _tlsVerifyFlags = ev->error_handle->esp_tls_cert_verify_flags;
                _sockErrno      = ev->error_handle->esp_transport_sock_errno;
                _transportErrCount = _transportErrCount + 1;
            }
            break;
        default:
            break;
    }
}

// ── Loop task ────────────────────────────────────────────────────────────────
static bool createClient() {
    snprintf(_clientId, sizeof(_clientId), "%s", WiFi.getHostname());
    snprintf(_uri, sizeof(_uri), "mqtts://%s:%d", MQTT_HOST, MQTT_PORT);
    snprintf(_statusTopic, sizeof(_statusTopic), "mqtt/status/%s/%s", MODE_STR, _clientId);
    snprintf(_logTopic, sizeof(_logTopic), "mqtt/logs/v%s/%s/%s", FW_VERSION, MODE_STR, _clientId);

    esp_mqtt_client_config_t cfg = {};
    cfg.uri                  = _uri;
    cfg.cert_pem             = CA_BUNDLE_PEM;     // verify chain + host name (SNI from uri)
    cfg.client_id            = _clientId;         // must be unique and match the topics
    cfg.username             = MQTT_USER;
    cfg.password             = MQTT_PASSWORD;
    cfg.protocol_ver         = MQTT_PROTOCOL_V_3_1_1;
    cfg.keepalive            = MQTT_KEEPALIVE;
    cfg.disable_clean_session = 0;
    cfg.lwt_topic            = _statusTopic;
    cfg.lwt_msg              = STATUS_OFFLINE;
    cfg.lwt_msg_len          = sizeof(STATUS_OFFLINE) - 1;
    cfg.lwt_qos              = 1;
    cfg.lwt_retain           = 1;
    cfg.reconnect_timeout_ms = MQTT_RECONNECT_DELAY_MS;
    cfg.network_timeout_ms   = MQTT_NETWORK_TIMEOUT_MS;

    _client = esp_mqtt_client_init(&cfg);
    if (_client == nullptr) return false;
    esp_mqtt_client_register_event(_client, (esp_mqtt_event_id_t)ESP_EVENT_ANY_ID,
                                   onMqttEvent, nullptr);
    return true;
}

// Stop the task (sends DISCONNECT if connected) and free the client, TLS
// session and buffers.
static void destroyClient() {
    if (_client == nullptr) return;
    if (_started) esp_mqtt_client_stop(_client);
    esp_mqtt_client_destroy(_client);
    _client     = nullptr;
    _started    = false;
    _connected  = false;
    _reportedUp = false;
}

static void reportEvents() {
    uint32_t n = _connectCount;
    if (n != _seenConnect) {
        _seenConnect = n;
        _reportedUp  = true;
        logMsg("[MQTT] Connected to %s as %s (heap free=%u largest=%u)",
               _uri, _clientId,
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }

    // esp_mqtt also reports DISCONNECTED after every failed connect attempt;
    // only log the loss of an established session.
    n = _disconnectCount;
    if (n != _seenDisconnect) {
        _seenDisconnect = n;
        if (_reportedUp && !_connected) {
            _reportedUp = false;
            logMsg("[MQTT] Disconnected");
        }
    }

    n = _transportErrCount;
    if (n != _seenTransport) {
        uint32_t errors = n - _seenTransport;
        _seenTransport = n;
        // esp_mqtt retries every MQTT_RECONNECT_DELAY_MS; log at most once a minute.
        if (_lastTransportLogMs == 0 || millis() - _lastTransportLogMs >= 60000UL) {
            _lastTransportLogMs = millis();
            logMsg("[MQTT] Transport error x%u: esp_err=0x%x tls=-0x%x verify=0x%x errno=%d",
                   (unsigned)errors, _tlsEspErr, -_tlsStackErr, _tlsVerifyFlags, _sockErrno);
        }
    }

    n = _refusedCount;
    if (n != _seenRefused) {
        _seenRefused = n;
        int code = _refusedCode;
        if (code == MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED ||
            code == MQTT_CONNECTION_REFUSE_BAD_USERNAME) {
            // Retrying won't fix credentials: stop esp_mqtt's own reconnect
            // loop and try again in minutes.
            logMsg("[MQTT] Connection refused: not authorized (code %d), retry in %lu s",
                   code, (unsigned long)(MQTT_AUTH_BACKOFF_MS / 1000));
            destroyClient();
            _holdOff      = true;
            _startAfterMs = millis() + MQTT_AUTH_BACKOFF_MS;
        } else {
            logMsg("[MQTT] Connection refused by broker (code %d)", code);
        }
    }
}

void mqttInit() {
    _client    = nullptr;
    _started   = false;
    _suspended = false;
    _holdOff   = false;
}

void mqttUpdate() {
    reportEvents();

    if (_suspended || _started) return;
    if (_holdOff && (int32_t)(millis() - _startAfterMs) < 0) return;
    // TLS needs the clock (certificate dates); metrics need it for timestamps.
    if (!wifiIsConnected() || !clockIsSet()) return;
    _holdOff = false;

    if (_client == nullptr && !createClient()) {
        logMsg("[MQTT] esp_mqtt_client_init failed");
        _holdOff      = true;
        _startAfterMs = millis() + MQTT_RECONNECT_DELAY_MS;
        return;
    }
    if (esp_mqtt_client_start(_client) != ESP_OK) {
        logMsg("[MQTT] esp_mqtt_client_start failed");
        destroyClient();
        _holdOff      = true;
        _startAfterMs = millis() + MQTT_RECONNECT_DELAY_MS;
        return;
    }
    _started = true;
    logMsg("[MQTT] Client started: %s as %s", _uri, _clientId);
}

void mqttOnWifiConnect() {
    // Nothing to do: mqttUpdate() starts the client once the clock is set,
    // and esp_mqtt reconnects by itself after a WiFi drop.
}

void mqttOnWifiDisconnect() {
    // esp_mqtt notices the dead socket and reconnects by itself; nothing to do.
}

void mqttPlannedDisconnect() {
    _suspended = true;
    if (_client == nullptr) return;

    if (_started && _connected) {
        _ackedMsgId = -1;
        uint32_t t0 = millis();
        int id = esp_mqtt_client_publish(_client, _statusTopic, STATUS_OFFLINE, 0, 1, 1);
        bool acked = false;
        while (id > 0 && millis() - t0 < MQTT_OFFLINE_ACK_TIMEOUT_MS) {
            if (_ackedMsgId == id) { acked = true; break; }
            delay(10);
        }
        // Still connected: this line reaches the log topic before DISCONNECT.
        logMsg("[MQTT] Planned disconnect: \"offline\" %s after %lu ms",
               acked ? "acknowledged" : "NOT acknowledged",
               (unsigned long)(millis() - t0));
    }
    destroyClient();   // DISCONNECT -> broker discards the will
    Serial.printf("[MQTT] Client stopped (heap free=%u largest=%u)\n",
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

void mqttResume() {
    _suspended = false;
    _holdOff   = false;
}

bool mqttPublish(const char* payload) {
    if (_client == nullptr || !_connected) return false;
    return esp_mqtt_client_publish(_client, MQTT_TOPIC, payload, 0, 0, 0) >= 0;
}

bool mqttLog(const char* message) {
    if (_client == nullptr || !_connected) return false;
    return esp_mqtt_client_publish(_client, _logTopic, message, 0, 0, 0) >= 0;
}

bool mqttIsConnected() {
    return _client != nullptr && _connected;
}
