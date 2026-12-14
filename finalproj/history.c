#include "history.h"
#include "esp_partition.h"
#include "esp_log.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static const esp_partition_t *partition;
static SemaphoreHandle_t flash_mutex;
static uint32_t next_slot, next_index = 1;
#define PER_SECTOR (4096 / sizeof(record_t))
#define SLOT_COUNT (0x80000 / sizeof(record_t))

// Only history_init and the single storage task update the sequence bounds.
typedef struct {
    bool used;
    uint8_t node[6];
    uint32_t boot, highest;
} sequence_bound_t;
static sequence_bound_t bounds[MAX_NODES];

static sequence_bound_t *bound_for(const sample_t *sample) {
    for (unsigned i = 0; i < MAX_NODES; i++) {
        if (!bounds[i].used || !memcmp(bounds[i].node, sample->node, sizeof(sample->node)))
            return &bounds[i];
    }
    return NULL;
}

static void remember(sequence_bound_t *bound, const sample_t *sample, uint32_t highest) {
    if (!bound) return;
    bound->used = true;
    memcpy(bound->node, sample->node, sizeof(bound->node));
    bound->boot = sample->boot;
    bound->highest = highest;
}

esp_err_t history_init(void) {
    partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "history");
    if (!partition || partition->size != 0x80000) return ESP_ERR_NOT_FOUND;
    flash_mutex = xSemaphoreCreateMutex();
    record_t *sector = malloc(4096);
    if (!flash_mutex || !sector) { free(sector); return ESP_ERR_NO_MEM; }
    for (uint32_t start = 0; start < SLOT_COUNT; start += PER_SECTOR) {
        esp_err_t err = esp_partition_read(partition, start * sizeof(record_t), sector, 4096);
        if (err != ESP_OK) { free(sector); return err; }
        for (unsigned i = 0; i < PER_SECTOR; i++) {
            if (!record_valid(&sector[i])) continue;
            const sample_t *s = &sector[i].sample;
            sequence_bound_t *bound = bound_for(s);
            if (bound && (!bound->highest || (bound->boot == s->boot && s->sequence > bound->highest)))
                remember(bound, s, s->sequence);
            app.history_count++;
            state_observe(&sector[i], 0xffff, -1, false);
            if (sector[i].index >= next_index) {
                next_index = sector[i].index + 1;
                next_slot = (start + i + 1) % SLOT_COUNT;
            }
        }
    }
    free(sector);
    app.history_latest = next_index - 1;
    ESP_LOGI("history", "Recovered %lu valid records, next index %lu", (unsigned long)app.history_count, (unsigned long)next_index);
    return ESP_OK;
}

typedef struct { const sample_t *sample; uint32_t highest; bool found; } lookup_t;
static bool find_sample(const record_t *record, void *context) {
    lookup_t *lookup = context;
    const sample_t *s = &record->sample;
    if (s->boot == lookup->sample->boot && !memcmp(s->node, lookup->sample->node, sizeof(s->node))) {
        if (s->sequence > lookup->highest) lookup->highest = s->sequence;
        if (s->sequence == lookup->sample->sequence) lookup->found = true;
    }
    return true;
}

esp_err_t history_visit(history_visitor_t visitor, void *context) {
    record_t *sector = malloc(4096);
    if (!sector) return ESP_ERR_NO_MEM;
    xSemaphoreTake(flash_mutex, portMAX_DELAY);
    uint32_t ceiling = next_index;
    xSemaphoreGive(flash_mutex);
    // Physical order is unspecified after wrap; consumers sort by index/time.
    for (uint32_t start = 0; start < SLOT_COUNT; start += PER_SECTOR) {
        xSemaphoreTake(flash_mutex, portMAX_DELAY);
        esp_err_t err = esp_partition_read(partition, start * sizeof(record_t), sector, 4096);
        xSemaphoreGive(flash_mutex);
        if (err != ESP_OK) { free(sector); return err; }
        for (unsigned i = 0; i < PER_SECTOR; i++) {
            if (record_valid(&sector[i]) && sector[i].index < ceiling && !visitor(&sector[i], context)) {
                free(sector); return ESP_OK;
            }
        }
        taskYIELD();
    }
    free(sector);
    return ESP_OK;
}

// A failed write or verification read can leave a complete record in flash.
// Retain the exact bytes and sender until a successful read settles the outcome.
static record_t pending;
static uint16_t pending_source;
static int16_t pending_lqi;

static esp_err_t verify_pending(bool recovering) {
    record_t stored;
    xSemaphoreTake(flash_mutex, portMAX_DELAY);
    esp_err_t err = esp_partition_read(partition, next_slot * sizeof(stored), &stored, sizeof(stored));
    bool committed = err == ESP_OK && !memcmp(&pending, &stored, sizeof(stored));
    if (committed) {
        next_index++;
        next_slot = (next_slot + 1) % SLOT_COUNT;
    }
    xSemaphoreGive(flash_mutex);
    if (err != ESP_OK) return err;
    if (!committed) {
        if (!recovering || (record_valid(&stored) && stored.index == pending.index))
            return ESP_ERR_INVALID_CRC;
        // The previous attempt left a blank or torn slot. Normal append handles both.
        pending.index = 0;
        return ESP_OK;
    }
    sequence_bound_t *bound = bound_for(&stored.sample);
    if (bound && stored.sample.sequence > bound->highest)
        remember(bound, &stored.sample, stored.sample.sequence);
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    app.history_latest = stored.index;
    if (app.history_count < SLOT_COUNT) app.history_count++;
    xSemaphoreGive(state_mutex);
    state_observe(&stored, pending_source, pending_lqi, true);
    pending.index = 0;
    return ESP_OK;
}

esp_err_t history_store(const incoming_t *incoming, bool *duplicate) {
    *duplicate = false;
    if (pending.index) {
        esp_err_t err = verify_pending(true);
        if (err != ESP_OK) return err;
    }

    const sample_t *s = &incoming->sample;
    sequence_bound_t *bound = bound_for(s);
    if (!bound || !bound->highest || s->boot != bound->boot || s->sequence <= bound->highest) {
        lookup_t lookup = {.sample = s};
        esp_err_t err = history_visit(find_sample, &lookup);
        if (err != ESP_OK) return err;
        remember(bound, s, lookup.highest);
        *duplicate = lookup.found;
        if (*duplicate) return ESP_OK;
    }

    record_t record = {.magic = SAMPLE_MAGIC, .sample = incoming->sample,
                       .received_at = epoch_s(), .hub_boot = app.boot, .hub_uptime = uptime_s()};
    if (record.received_at && incoming->sample.age_s <= record.received_at)
        record.measured_at = record.received_at - incoming->sample.age_s;
    esp_err_t err = ESP_OK;
    xSemaphoreTake(flash_mutex, portMAX_DELAY);
    // A torn write may occupy the next slot after reboot; skip that entire sector.
    if (next_slot % PER_SECTOR) {
        record_t existing;
        err = esp_partition_read(partition, next_slot * sizeof(record_t), &existing, sizeof(existing));
        if (err == ESP_OK) {
            const uint8_t *p = (const uint8_t *)&existing;
            for (unsigned i = 0; i < sizeof(existing); i++) {
                if (p[i] != 0xff) { next_slot = ((next_slot / PER_SECTOR + 1) * PER_SECTOR) % SLOT_COUNT; break; }
            }
        }
    }
    if (err == ESP_OK && next_slot % PER_SECTOR == 0)
        err = esp_partition_erase_range(partition, next_slot * sizeof(record_t), 4096);
    record.index = next_index;
    record.crc = record_crc(&record, offsetof(record_t, crc));
    if (err == ESP_OK) {
        pending = record;
        pending_source = incoming->source;
        pending_lqi = incoming->lqi;
        err = esp_partition_write(partition, next_slot * sizeof(record_t), &record, sizeof(record));
    }
    xSemaphoreGive(flash_mutex);
    if (err != ESP_OK) return err;
    err = verify_pending(false);
    if (err != ESP_OK) return err;
    char id[13]; node_id(record.sample.node, id);
    ESP_LOGI("sample", "stored node=%s boot=%08lx seq=%lu temp=%d humidity=%u valid=%u age=%lu lqi=%d index=%lu",
        id, (unsigned long)record.sample.boot, (unsigned long)record.sample.sequence,
        record.sample.temperature_centi, record.sample.humidity_centi, !!(record.sample.flags & SAMPLE_VALID),
        (unsigned long)record.sample.age_s, incoming->lqi, (unsigned long)record.index);
    return ESP_OK;
}
