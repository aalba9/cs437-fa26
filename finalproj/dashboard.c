#include "app.h"
#include "history.h"
#include "summary.h"
#include "esp_http_server.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_system.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static esp_timer_handle_t reconnect_timer;
static bool sntp_started;
extern const char html_start[] asm("_binary_index_html_start");
extern const char html_end[] asm("_binary_index_html_end");
extern const char js_start[] asm("_binary_app_js_start");
extern const char js_end[] asm("_binary_app_js_end");
extern const char css_start[] asm("_binary_style_css_start");
extern const char css_end[] asm("_binary_style_css_end");

static esp_err_t asset(httpd_req_t *request) {
    const char *start = html_start, *end = html_end, *type = "text/html; charset=utf-8";
    if (!strcmp(request->uri, "/app.js")) { start = js_start; end = js_end; type = "text/javascript; charset=utf-8"; }
    if (!strcmp(request->uri, "/style.css")) { start = css_start; end = css_end; type = "text/css; charset=utf-8"; }
    httpd_resp_set_type(request, type);
    httpd_resp_set_hdr(request, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(request, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(request, "Content-Security-Policy", "default-src 'self'; img-src 'self' data:; script-src 'self'; style-src 'self'; connect-src 'self'; object-src 'none'; base-uri 'none'; frame-ancestors 'none'");
    return httpd_resp_send(request, start, end - start - 1);
}
static int row_json(char *out, size_t size, const record_t *record) {
    char id[13], temp[24] = "null", humidity[24] = "null", timestamp[24] = "null";
    node_id(record->sample.node, id);
    if (record->sample.flags & SAMPLE_VALID) {
        snprintf(temp, sizeof(temp), "%.2f", record->sample.temperature_centi / 100.0);
        snprintf(humidity, sizeof(humidity), "%.2f", record->sample.humidity_centi / 100.0);
    }
    uint32_t when = record_epoch(record);
    if (when) snprintf(timestamp, sizeof(timestamp), "%lu", (unsigned long)when);
    return snprintf(out, size, "{\"node\":\"%s\",\"boot\":%lu,\"sequence\":%lu,\"index\":%lu,\"timestamp\":%s,"
        "\"temperature_c\":%s,\"humidity_pct\":%s,\"age_at_receive_s\":%lu,\"dropped\":%lu,\"local\":%s}",
        id, (unsigned long)record->sample.boot, (unsigned long)record->sample.sequence, (unsigned long)record->index,
        timestamp, temp, humidity, (unsigned long)record->sample.age_s, (unsigned long)record->sample.dropped,
        record->sample.flags & SAMPLE_LOCAL ? "true" : "false");
}
static esp_err_t status(httpd_req_t *request) {
    app_state_t snapshot;
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    app.http_requests++;
    snapshot = app;
    xSemaphoreGive(state_mutex);
    wifi_ap_record_t ap;
    if (snapshot.wifi_connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        snapshot.wifi_rssi = ap.rssi; snapshot.wifi_channel = ap.primary;
    }
    char *body = malloc(4096);
    if (!body) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    uint32_t now = uptime_s();
    int n = snprintf(body, 4096,
        "{\"version\":\"0.1.0\",\"role\":\"coordinator\",\"boot\":%lu,\"uptime_s\":%lu,\"now\":%lu,"
        "\"interval_s\":%d,\"expected_nodes\":3,\"free_heap\":%lu,"
        "\"wifi\":{\"connected\":%s,\"mode\":\"STA\",\"ip\":\"%s\",\"channel\":%u,\"rssi\":%d},"
        "\"mesh\":{\"connected\":%s,\"protocol\":\"Zigbee\",\"channel\":%u,\"join_remaining_s\":%lu},"
        "\"counters\":{\"sensor_errors\":%lu,\"duplicates\":%lu,\"storage_errors\":%lu,\"rx_overflow\":%lu,"
        "\"invalid_packets\":%lu,\"http_requests\":%lu,\"history_slots_used\":%lu,\"history_latest\":%lu},\"nodes\":[",
        (unsigned long)snapshot.boot, (unsigned long)now, (unsigned long)epoch_s(), SAMPLE_INTERVAL_S,
        (unsigned long)esp_get_free_heap_size(), snapshot.wifi_connected ? "true" : "false", snapshot.ip,
        snapshot.wifi_channel, snapshot.wifi_rssi, snapshot.mesh_connected ? "true" : "false", snapshot.zigbee_channel,
        (unsigned long)(snapshot.join_deadline > now ? snapshot.join_deadline - now : 0),
        (unsigned long)snapshot.sensor_errors, (unsigned long)snapshot.duplicates, (unsigned long)snapshot.storage_errors,
        (unsigned long)snapshot.rx_overflow, (unsigned long)snapshot.invalid_packets, (unsigned long)snapshot.http_requests,
        (unsigned long)snapshot.history_count, (unsigned long)snapshot.history_latest);
    bool first = true;
    for (int i = 0; i < MAX_NODES; i++) {
        const node_state_t *node = &snapshot.nodes[i];
        if (!node->used) continue;
        char row[420]; row_json(row, sizeof(row), &node->latest);
        uint32_t sample_age = now - node->latest.hub_uptime + node->latest.sample.age_s;
        bool stale = !node->seen_this_boot || node->latest.hub_boot != app.boot || sample_age > 2 * SAMPLE_INTERVAL_S;
        n += snprintf(body + n, 4096 - n, "%s{\"reading\":%s,\"location\":\"%s\",\"stale\":%s,\"lqi\":%d,\"address\":%u,\"received_this_boot\":%lu}",
                      first ? "" : ",", row, sensor_location(&node->latest.sample), stale ? "true" : "false",
                      node->lqi, node->address, (unsigned long)node->received);
        first = false;
    }
    n += snprintf(body + n, 4096 - n, "]}");
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(request, body, n);
    free(body);
    return err;
}
typedef struct {
    httpd_req_t *request;
    bool first, csv;
    esp_err_t error;
    size_t used;
    char buffer[2048];
} stream_t;
static bool flush(stream_t *stream) {
    if (stream->used) stream->error = httpd_resp_send_chunk(stream->request, stream->buffer, stream->used);
    stream->used = 0;
    return stream->error == ESP_OK;
}
static bool history_row(const record_t *record, void *context) {
    stream_t *stream = context;
    uint32_t when = record_epoch(record), now = epoch_s();
    if (when && now && now > when && now - when > HISTORY_SECONDS) return true;
    if (!when && (record->hub_boot != app.boot || uptime_s() - record->hub_uptime + record->sample.age_s > HISTORY_SECONDS)) return true;
    if (stream->used > sizeof(stream->buffer) - 512 && !flush(stream)) return false;
    if (stream->csv) {
        char id[13], timestamp[24] = "", temp[24] = "", humidity[24] = "";
        node_id(record->sample.node, id);
        if (when) snprintf(timestamp, sizeof(timestamp), "%lu", (unsigned long)when);
        if (record->sample.flags & SAMPLE_VALID) {
            snprintf(temp, sizeof(temp), "%.2f", record->sample.temperature_centi / 100.0);
            snprintf(humidity, sizeof(humidity), "%.2f", record->sample.humidity_centi / 100.0);
        }
        stream->used += snprintf(stream->buffer + stream->used, sizeof(stream->buffer) - stream->used,
            "%s,%lu,%lu,%lu,%s,%s,%s,%lu,%lu\r\n", id, (unsigned long)record->sample.boot,
            (unsigned long)record->sample.sequence, (unsigned long)record->index, timestamp, temp, humidity,
            (unsigned long)record->sample.age_s, (unsigned long)record->sample.dropped);
    } else {
        if (!stream->first) stream->buffer[stream->used++] = ',';
        stream->used += row_json(stream->buffer + stream->used, sizeof(stream->buffer) - stream->used, record);
    }
    stream->first = false;
    return true;
}
static esp_err_t history(httpd_req_t *request) {
    stream_t *stream = calloc(1, sizeof(*stream));
    if (!stream) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    stream->request = request; stream->first = true; stream->csv = !strcmp(request->uri, "/api/history.csv");
    httpd_resp_set_type(request, stream->csv ? "text/csv" : "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    if (stream->csv) httpd_resp_set_hdr(request, "Content-Disposition", "attachment; filename=climate-history.csv");
    const char *prefix = stream->csv ? "node,boot,sequence,index,timestamp,temperature_c,humidity_pct,age_at_receive_s,dropped\r\n" : "[";
    stream->error = httpd_resp_send_chunk(request, prefix, strlen(prefix));
    esp_err_t err = stream->error == ESP_OK ? history_visit(history_row, stream) : stream->error;
    if (err == ESP_OK && stream->error == ESP_OK && flush(stream)) {
        if (!stream->csv) stream->error = httpd_resp_send_chunk(request, "]", 1);
        if (stream->error == ESP_OK) stream->error = httpd_resp_send_chunk(request, NULL, 0);
    }
    if (err == ESP_OK) err = stream->error;
    free(stream);
    return err;
}
static void reconnect(void *unused) { esp_wifi_connect(); }
static void network_event(void *unused, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) esp_wifi_connect();
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *event = data;
        xSemaphoreTake(state_mutex, portMAX_DELAY); app.wifi_connected = false; xSemaphoreGive(state_mutex);
        ESP_LOGW("wifi", "Disconnected reason=%u; retrying in 5s", event->reason);
        esp_timer_stop(reconnect_timer);
        esp_timer_start_once(reconnect_timer, 5000000);
    }
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = data;
        esp_timer_stop(reconnect_timer);
        xSemaphoreTake(state_mutex, portMAX_DELAY);
        app.wifi_connected = true;
        snprintf(app.ip, sizeof(app.ip), IPSTR, IP2STR(&event->ip_info.ip));
        xSemaphoreGive(state_mutex);
        ESP_LOGI("wifi", "DASHBOARD http://" IPSTR "/ (STA only)", IP2STR(&event->ip_info.ip));
        if (!sntp_started) { esp_netif_sntp_start(); sntp_started = true; }
    }
}
void network_start(void) {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *station = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(station, "climate-hub");
    esp_timer_create_args_t timer_args = {.callback = reconnect, .name = "wifi_retry"};
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &reconnect_timer));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, network_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, network_event, NULL));
    esp_sntp_config_t time_config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    time_config.start = false;
    ESP_ERROR_CHECK(esp_netif_sntp_init(&time_config));
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    wifi_config_t config = {.sta = {.ssid = PROJECT_WIFI_SSID, .password = PROJECT_WIFI_PASSWORD,
                                    .threshold.authmode = WIFI_AUTH_WPA2_PSK,
                                    .pmf_cfg = {.capable = true, .required = false}}};
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
    ESP_ERROR_CHECK(esp_wifi_start());
    httpd_config_t http = HTTPD_DEFAULT_CONFIG();
    http.stack_size = 8192; http.max_open_sockets = 3; http.lru_purge_enable = true;
    http.send_wait_timeout = 5; http.recv_wait_timeout = 5;
    httpd_handle_t server;
    ESP_ERROR_CHECK(httpd_start(&server, &http));
    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = asset},
        {.uri = "/app.js", .method = HTTP_GET, .handler = asset},
        {.uri = "/style.css", .method = HTTP_GET, .handler = asset},
        {.uri = "/api/status", .method = HTTP_GET, .handler = status},
        {.uri = "/api/summary", .method = HTTP_GET, .handler = summary_http},
        {.uri = "/api/history", .method = HTTP_GET, .handler = history},
        {.uri = "/api/history.csv", .method = HTTP_GET, .handler = history},
    };
    for (unsigned i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) ESP_ERROR_CHECK(httpd_register_uri_handler(server, &routes[i]));
}
