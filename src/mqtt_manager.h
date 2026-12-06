#pragma once
#include <stdbool.h>
#include <stdint.h>

// MQTT over TLS via ESP-IDF esp_mqtt. The client runs in its own task and
// reconnects by itself; everything below is called from the Arduino loop task
// unless noted otherwise.

void mqttInit();

// Call every loop(): starts the client once WiFi is up and the clock is set,
// reports connection events, and applies the auth-refusal back-off.
void mqttUpdate();

bool mqttPublish(const char* payload);   // metrics topic, QoS 0
bool mqttLog(const char* message);       // log topic, QoS 0
bool mqttIsConnected();

// Called by main.cpp from WiFi event callbacks (WiFi event task). esp_mqtt
// reconnects on its own, so these only record the state.
void mqttOnWifiConnect();
void mqttOnWifiDisconnect();

// Planned disconnect (OTA reboot, health-watchdog restart): publish "offline"
// to the status topic (QoS 1, retained), wait for the PUBACK, disconnect
// cleanly (the broker discards the will), stop and free the client.
// The client stays down until mqttResume(). Safe to call when not connected.
void mqttPlannedDisconnect();

// Undo mqttPlannedDisconnect() (e.g. after a failed OTA); mqttUpdate()
// restarts the client.
void mqttResume();
