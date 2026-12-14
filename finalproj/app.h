#pragma once
#include "project_config.h"
#include "protocol.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#if PROJECT_SLEEPY
#if !CONFIG_ZB_ZED || !CONFIG_PM_ENABLE || !CONFIG_FREERTOS_USE_TICKLESS_IDLE || PROJECT_HUB
#error "Sleepy build requires a Zigbee end device and automatic light sleep"
#endif
#define PROJECT_ROLE "sleepy"
#else
#if CONFIG_ZB_ZED
#error "Hub and router require the Zigbee coordinator/router library"
#endif
#define PROJECT_ROLE (PROJECT_HUB ? "coordinator" : "router")
#endif

#define MAX_NODES 3
// Keep the dashboard and hourly brief independent of Zigbee join order.
static inline const char *sensor_location(const sample_t *sample) {
    if (sample->flags & SAMPLE_LOCAL) return "Living room";
    switch ((sample->node[4] << 8) | sample->node[5]) {
        case 0x3f14: return "Bedroom";
        case 0xf170: return "Outdoors";
        default: return "Unknown";
    }
}

typedef struct {
    sample_t sample;
    uint16_t source;
    int16_t lqi;
} incoming_t;
typedef struct {
    bool used;
    record_t latest;
    uint32_t last_seen_uptime;
    bool seen_this_boot;
    uint16_t address;
    int16_t lqi;
    uint32_t received;
} node_state_t;
typedef struct {
    bool wifi_connected, mesh_connected;
    uint8_t wifi_channel, zigbee_channel;
    uint16_t zigbee_address;
    int wifi_rssi;
    char ip[16];
    uint32_t boot, sensor_errors, duplicates, storage_errors, rx_overflow, invalid_packets;
    uint32_t tx_attempts, tx_failed, app_acks, queue_dropped, http_requests;
    uint32_t join_deadline;
    uint32_t history_count, history_latest;
    uint8_t node[6];
    node_state_t nodes[MAX_NODES];
} app_state_t;
extern app_state_t app;
extern SemaphoreHandle_t state_mutex;
extern QueueHandle_t incoming_queue, ack_queue;
uint32_t uptime_s(void);
uint32_t epoch_s(void);
uint32_t record_epoch(const record_t *r);
void state_observe(const record_t *record, uint16_t address, int lqi, bool live);
esp_err_t aht20_init(void);
esp_err_t aht20_read(int16_t *temperature, uint16_t *humidity);
void mesh_start(void);
esp_err_t mesh_send(uint16_t destination, const sample_t *sample);
void network_start(void);
void hub_led_start(void);
