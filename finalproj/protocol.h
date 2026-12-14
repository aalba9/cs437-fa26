#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SAMPLE_MAGIC 0x314d5443u
#define ACK_MAGIC 0x31415443u
#define SAMPLE_VALID 1u
#define SAMPLE_LOCAL 2u
#define QUEUE_CAPACITY 32
#define SAMPLE_INTERVAL_S 60
#define MAX_SAMPLE_AGE_S (7u * 86400u)
#define HISTORY_SECONDS 86400u

// Version 1, little endian. Both peers are ESP32-C6. Never send C pointers.
typedef struct {
    uint32_t magic;
    uint8_t node[6];
    uint16_t flags;
    uint32_t boot;
    uint32_t sequence;
    uint32_t uptime_s;
    uint32_t age_s;
    int16_t temperature_centi;
    uint16_t humidity_centi;
    uint32_t dropped;
} sample_t;
_Static_assert(sizeof(sample_t) == 36, "wire format changed");

typedef struct {
    uint32_t magic, index, received_at, measured_at, hub_boot, hub_uptime;
    sample_t sample;
    uint32_t crc;
} record_t;
_Static_assert(sizeof(record_t) == 64, "flash record must be 64 bytes");

bool sample_valid(const sample_t *sample);
bool sample_same_key(const sample_t *a, const sample_t *b);
uint32_t record_crc(const void *data, size_t length);
bool record_valid(const record_t *record);
void node_id(const uint8_t node[6], char out[13]);
