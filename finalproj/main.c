#include "app.h"
#include "history.h"
#include "summary.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "freertos/task.h"
#include <string.h>
#include <time.h>

app_state_t app;
SemaphoreHandle_t state_mutex;
QueueHandle_t incoming_queue, ack_queue;
uint32_t uptime_s(void) { return (uint32_t)(esp_timer_get_time() / 1000000); }
uint32_t epoch_s(void) { time_t now = time(NULL); return now >= 1704067200 ? (uint32_t)now : 0; }
uint32_t record_epoch(const record_t *r) {
    if (r->measured_at) return r->measured_at;
    uint32_t now = epoch_s(), up = uptime_s();
    if (!now || r->hub_boot != app.boot || up < r->hub_uptime) return 0;
    return now - (up - r->hub_uptime) - r->sample.age_s;
}
void state_observe(const record_t *record, uint16_t address, int lqi, bool live) {
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    node_state_t *node = NULL;
    for (int i = 0; i < MAX_NODES; i++) {
        if (app.nodes[i].used && !memcmp(app.nodes[i].latest.sample.node, record->sample.node, 6)) { node = &app.nodes[i]; break; }
    }
    if (!node) for (int i = 0; i < MAX_NODES; i++) if (!app.nodes[i].used) { node = &app.nodes[i]; break; }
    if (node) {
        node->used = true;
        if (record->index > node->latest.index) node->latest = *record;
        if (live) {
            node->seen_this_boot = true; node->last_seen_uptime = uptime_s();
            node->address = address; node->lqi = lqi; node->received++;
        }
    }
    xSemaphoreGive(state_mutex);
}
static sample_t take_sample(uint32_t sequence) {
    sample_t sample = {.magic = SAMPLE_MAGIC, .boot = app.boot, .sequence = sequence,
                       .uptime_s = uptime_s(), .flags = PROJECT_HUB ? SAMPLE_LOCAL : 0};
    memcpy(sample.node, app.node, 6);
    esp_err_t err = aht20_read(&sample.temperature_centi, &sample.humidity_centi);
    if (err == ESP_OK) sample.flags |= SAMPLE_VALID;
    // An out-of-range reading must be acknowledged as an error, not block the FIFO.
    if (err != ESP_OK || !sample_valid(&sample)) {
        sample.flags &= ~SAMPLE_VALID;
        xSemaphoreTake(state_mutex, portMAX_DELAY); app.sensor_errors++; xSemaphoreGive(state_mutex);
    }
    return sample;
}
static void sensor_task(void *unused) {
    sample_t pending[QUEUE_CAPACITY];
    unsigned head = 0, count = 0;
    uint32_t sequence = 0, next_sample = 0, next_send = 0;
    for (;;) {
        uint32_t now = uptime_s();
        unsigned expired = 0;
        while (count && now - pending[head].uptime_s > MAX_SAMPLE_AGE_S) {
            head = (head + 1) % QUEUE_CAPACITY;
            count--;
            expired++;
        }
        if (expired) {
            next_send = 0;
            xSemaphoreTake(state_mutex, portMAX_DELAY);
            app.queue_dropped += expired;
            xSemaphoreGive(state_mutex);
        }
        if (now >= next_sample) {
            sample_t sample = take_sample(++sequence);
            next_sample = now + SAMPLE_INTERVAL_S;
            if (PROJECT_HUB) {
                incoming_t incoming = {.sample = sample, .source = 0, .lqi = -1};
                if (xQueueSend(incoming_queue, &incoming, 0) != pdTRUE) {
                    xSemaphoreTake(state_mutex, portMAX_DELAY); app.rx_overflow++; xSemaphoreGive(state_mutex);
                }
            } else if (count < QUEUE_CAPACITY) {
                pending[(head + count) % QUEUE_CAPACITY] = sample; count++;
            } else {
                // Preserve the unacknowledged head; make dropped measurements visible via sequence gaps.
                xSemaphoreTake(state_mutex, portMAX_DELAY); app.queue_dropped++; xSemaphoreGive(state_mutex);
            }
            char id[13]; node_id(sample.node, id);
            ESP_LOGI("sensor", "node=%s seq=%lu temp=%d humidity=%u valid=%u queue=%u",
                     id, (unsigned long)sequence, sample.temperature_centi, sample.humidity_centi,
                     !!(sample.flags & SAMPLE_VALID), count);
        }
        sample_t ack;
        while (xQueueReceive(ack_queue, &ack, 0) == pdTRUE) {
            if (count && sample_same_key(&pending[head], &ack)) {
                head = (head + 1) % QUEUE_CAPACITY; count--; next_send = 0;
                xSemaphoreTake(state_mutex, portMAX_DELAY); app.app_acks++; xSemaphoreGive(state_mutex);
                ESP_LOGI("mesh", "COMMITTED seq=%lu remaining=%u", (unsigned long)ack.sequence, count);
            }
        }
        xSemaphoreTake(state_mutex, portMAX_DELAY);
        bool ready = app.mesh_connected;
        uint32_t dropped = app.queue_dropped;
        xSemaphoreGive(state_mutex);
        if (!PROJECT_HUB && ready && count && now >= next_send) {
            sample_t outgoing = pending[head];
            // A sensor read may have crossed a one-second tick since the loop began.
            outgoing.age_s = uptime_s() - outgoing.uptime_s;
            if (outgoing.age_s > MAX_SAMPLE_AGE_S) continue;
            outgoing.dropped = dropped;
            esp_err_t err = mesh_send(0, &outgoing);
            xSemaphoreTake(state_mutex, portMAX_DELAY);
            app.tx_attempts++; if (err != ESP_OK) app.tx_failed++;
            xSemaphoreGive(state_mutex);
            next_send = now + 5;
        }
#if PROJECT_SLEEPY
        // The stack can also wake us via the queue on join or a commit ACK.
        uint32_t deadline = next_sample;
        if (ready && count && next_send < deadline) deadline = next_send;
        int64_t remaining = (int64_t)deadline * 1000000 - esp_timer_get_time();
        if (remaining > 0) {
            TickType_t ticks = (remaining * configTICK_RATE_HZ + 999999) / 1000000;
            xQueuePeek(ack_queue, &ack, ticks);
        }
#else
        vTaskDelay(pdMS_TO_TICKS(100));
#endif
    }
}
static void storage_task(void *unused) {
    incoming_t incoming;
    for (;;) {
        if (xQueueReceive(incoming_queue, &incoming, portMAX_DELAY) != pdTRUE) continue;
        bool duplicate = false;
        esp_err_t err = history_store(&incoming, &duplicate);
        xSemaphoreTake(state_mutex, portMAX_DELAY);
        if (duplicate) app.duplicates++;
        if (err != ESP_OK) app.storage_errors++;
        xSemaphoreGive(state_mutex);
        if (err != ESP_OK) { ESP_LOGE("history", "Commit failed: %s", esp_err_to_name(err)); continue; }
        if (!(incoming.sample.flags & SAMPLE_LOCAL)) {
            incoming.sample.magic = ACK_MAGIC;
            mesh_send(incoming.source, &incoming.sample);
        }
    }
}
void app_main(void) {
    state_mutex = xSemaphoreCreateMutex();
    incoming_queue = xQueueCreate(16, sizeof(incoming_t));
    ack_queue = xQueueCreate(8, sizeof(sample_t));
    configASSERT(state_mutex && incoming_queue && ack_queue);
    app.boot = esp_random();
    ESP_ERROR_CHECK(esp_read_mac(app.node, ESP_MAC_WIFI_STA));
    // Do not erase unrelated NVS or Zigbee credentials silently on an init failure.
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_LOGI("climate", "Climate Mesh v0.1 role=%s boot=%08lx", PROJECT_ROLE, (unsigned long)app.boot);
    ESP_ERROR_CHECK(aht20_init());
    if (PROJECT_HUB) {
        hub_led_start();
        ESP_ERROR_CHECK(history_init());
        configASSERT(xTaskCreate(storage_task, "history", 4096, NULL, 3, NULL) == pdPASS);
        network_start();
    }
    mesh_start();
    configASSERT(xTaskCreate(sensor_task, "sensor", 4096, NULL, 3, NULL) == pdPASS);
    if (PROJECT_HUB) summary_start();
}
