#pragma once
#include "app.h"

esp_err_t history_init(void);
// Application ACK is sent only after this returns ESP_OK (including duplicates).
esp_err_t history_store(const incoming_t *incoming, bool *duplicate);
// Visitor runs outside the flash lock. False stops traversal (e.g. disconnected HTTP client).
typedef bool (*history_visitor_t)(const record_t *record, void *context);
esp_err_t history_visit(history_visitor_t visitor, void *context);
