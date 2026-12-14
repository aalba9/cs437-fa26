#include "protocol.h"
#include <stdio.h>
#include <string.h>

bool sample_valid(const sample_t *s) {
    if (s->magic != SAMPLE_MAGIC || !s->sequence || (s->flags & ~(SAMPLE_VALID | SAMPLE_LOCAL))) return false;
    if (s->age_s > MAX_SAMPLE_AGE_S) return false;
    if (!(s->flags & SAMPLE_VALID)) return true;
    return s->temperature_centi >= -4000 && s->temperature_centi <= 8500 && s->humidity_centi <= 10000;
}
bool sample_same_key(const sample_t *a, const sample_t *b) {
    return !memcmp(a->node, b->node, 6) && a->boot == b->boot && a->sequence == b->sequence;
}
uint32_t record_crc(const void *data, size_t len) {
    const uint8_t *p = data;
    uint32_t crc = ~0u;
    while (len--) {
        crc ^= *p++;
        for (int bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}
bool record_valid(const record_t *r) {
    return r->magic == SAMPLE_MAGIC && r->index && sample_valid(&r->sample) &&
           r->crc == record_crc(r, offsetof(record_t, crc));
}
void node_id(const uint8_t node[6], char out[13]) {
    snprintf(out, 13, "%02x%02x%02x%02x%02x%02x", node[0], node[1], node[2], node[3], node[4], node[5]);
}
