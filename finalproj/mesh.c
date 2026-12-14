// Commissioning flow follows Espressif's CC0 HA examples; application protocol is project code.
#include "app.h"
#include "esp_zigbee_core.h"
#include "aps/esp_zigbee_aps.h"
#include "ha/esp_zigbee_ha_standard.h"
#include "esp_log.h"
#include "esp_coexist.h"
#if PROJECT_SLEEPY
#include "esp_pm.h"
#include "zboss_api.h"
#endif
#include "freertos/task.h"
#include <string.h>

#define ENDPOINT 10
#define PROFILE 0x0104
#define CLUSTER 0xfc00
#define CHANNEL 25
static const char *TAG = "mesh";

static void commission(uint8_t mode) {
    esp_err_t err = esp_zb_bdb_start_top_level_commissioning(mode);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Commissioning busy: %s", esp_err_to_name(err));
        esp_zb_scheduler_alarm(commission, mode, 5000);
    }
}
static void connected(void) {
    xSemaphoreTake(state_mutex, portMAX_DELAY);
    app.mesh_connected = true;
    app.zigbee_address = esp_zb_get_short_address();
    app.zigbee_channel = esp_zb_get_current_channel();
    xSemaphoreGive(state_mutex);
    ESP_LOGI(TAG, "READY role=%s PAN=%04x channel=%u address=%04x", PROJECT_ROLE,
             esp_zb_get_pan_id(), esp_zb_get_current_channel(), esp_zb_get_short_address());
#if PROJECT_SLEEPY
    // Sequence zero is reserved. Wake a pending sender immediately on join.
    sample_t wake = {0};
    xQueueSend(ack_queue, &wake, 0);
#endif
    if (PROJECT_HUB) {
        esp_zb_bdb_open_network(180);
        xSemaphoreTake(state_mutex, portMAX_DELAY);
        app.join_deadline = uptime_s() + 180;
        xSemaphoreGive(state_mutex);
        ESP_LOGI(TAG, "Joining allowed for 180 seconds; reboot hub to reopen");
    }
}
void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal) {
    esp_zb_app_signal_type_t type = *signal->p_app_signal;
    esp_err_t status = signal->esp_err_status;
    switch (type) {
#if PROJECT_SLEEPY
    case ESP_ZB_COMMON_SIGNAL_CAN_SLEEP:
        esp_zb_sleep_now();
        break;
#endif
    case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
        if (PROJECT_HUB) ESP_ERROR_CHECK(esp_coex_wifi_i154_enable());
        commission(ESP_ZB_BDB_MODE_INITIALIZATION);
        break;
    case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
        if (status != ESP_OK) esp_zb_scheduler_alarm(commission, ESP_ZB_BDB_MODE_INITIALIZATION, 5000);
        else if (esp_zb_bdb_is_factory_new()) commission(PROJECT_HUB ? ESP_ZB_BDB_MODE_NETWORK_FORMATION : ESP_ZB_BDB_MODE_NETWORK_STEERING);
        else connected();
        break;
    case ESP_ZB_BDB_SIGNAL_FORMATION:
        if (status == ESP_OK) connected();
        else esp_zb_scheduler_alarm(commission, ESP_ZB_BDB_MODE_NETWORK_FORMATION, 5000);
        break;
    case ESP_ZB_BDB_SIGNAL_STEERING:
        if (status == ESP_OK) connected();
        else esp_zb_scheduler_alarm(commission, ESP_ZB_BDB_MODE_NETWORK_STEERING, 5000);
        break;
    case ESP_ZB_ZDO_SIGNAL_LEAVE:
        xSemaphoreTake(state_mutex, portMAX_DELAY);
        app.mesh_connected = false;
        xSemaphoreGive(state_mutex);
        if (!PROJECT_HUB) esp_zb_scheduler_alarm(commission, ESP_ZB_BDB_MODE_NETWORK_STEERING, 5000);
        break;
    default:
        ESP_LOGI(TAG, "%s: %s", esp_zb_zdo_signal_to_string(type), esp_err_to_name(status));
        break;
    }
}
static bool receive(esp_zb_apsde_data_ind_t indication) {
    if (indication.profile_id != PROFILE || indication.cluster_id != CLUSTER || indication.dst_endpoint != ENDPOINT) return false;
    if (indication.status || indication.asdu_length != sizeof(sample_t) || !indication.asdu) return true;
    sample_t sample;
    memcpy(&sample, indication.asdu, sizeof(sample));
    if (PROJECT_HUB && sample_valid(&sample) && !(sample.flags & SAMPLE_LOCAL)) {
        incoming_t incoming = {.sample = sample, .source = indication.src_short_addr, .lqi = indication.lqi};
        if (xQueueSend(incoming_queue, &incoming, 0) != pdTRUE) {
            xSemaphoreTake(state_mutex, portMAX_DELAY); app.rx_overflow++; xSemaphoreGive(state_mutex);
        }
    } else if (!PROJECT_HUB && sample.magic == ACK_MAGIC && indication.src_short_addr == 0 && !memcmp(sample.node, app.node, 6)) {
        xQueueSend(ack_queue, &sample, 0);
    } else {
        xSemaphoreTake(state_mutex, portMAX_DELAY); app.invalid_packets++; xSemaphoreGive(state_mutex);
    }
    return true;
}
static void confirmed(esp_zb_apsde_data_confirm_t confirm) {
    if (confirm.status) {
        xSemaphoreTake(state_mutex, portMAX_DELAY); app.tx_failed++; xSemaphoreGive(state_mutex);
        ESP_LOGW(TAG, "APS delivery failed status=%u", confirm.status);
    }
}
esp_err_t mesh_send(uint16_t destination, const sample_t *sample) {
    esp_zb_apsde_data_req_t request = {
        .dst_addr_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT,
        .dst_addr.addr_short = destination, .dst_endpoint = ENDPOINT,
        .profile_id = PROFILE, .cluster_id = CLUSTER, .src_endpoint = ENDPOINT,
        .asdu_length = sizeof(*sample), .asdu = (uint8_t *)sample,
        .tx_options = ESP_ZB_APSDE_TX_OPT_ACK_TX, .radius = 10,
    };
    esp_zb_lock_acquire(portMAX_DELAY);
    esp_err_t err = esp_zb_aps_data_request(&request);
#if PROJECT_SLEEPY
    // The parent buffers both the APS ACK and the hub's later flash commit ACK.
    if (err == ESP_OK) zb_zdo_pim_start_turbo_poll_continuous(1000);
#endif
    esp_zb_lock_release();
    return err;
}
static void mesh_task(void *unused) {
#if PROJECT_SLEEPY
    esp_zb_cfg_t config = {.esp_zb_role = ESP_ZB_DEVICE_TYPE_ED,
                          .nwk_cfg.zed_cfg = {.ed_timeout = ESP_ZB_ED_AGING_TIMEOUT_64MIN,
                                              .keep_alive = 30000}};
    esp_zb_sleep_enable(true);
#else
    esp_zb_cfg_t config = {.esp_zb_role = PROJECT_HUB ? ESP_ZB_DEVICE_TYPE_COORDINATOR : ESP_ZB_DEVICE_TYPE_ROUTER,
                          .install_code_policy = false, .nwk_cfg.zczr_cfg.max_children = 8};
#endif
    esp_zb_init(&config);
#if PROJECT_SLEEPY
    esp_zb_set_rx_on_when_idle(false);
#endif
    esp_zb_temperature_sensor_cfg_t sensor = ESP_ZB_DEFAULT_TEMPERATURE_SENSOR_CONFIG();
    esp_zb_ep_list_t *endpoints = esp_zb_temperature_sensor_ep_create(ENDPOINT, &sensor);
    ESP_ERROR_CHECK(esp_zb_device_register(endpoints));
    esp_zb_aps_data_indication_handler_register(receive);
    esp_zb_aps_data_confirm_handler_register(confirmed);
    ESP_ERROR_CHECK(esp_zb_set_primary_network_channel_set(1UL << CHANNEL));
    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_stack_main_loop();
}
void mesh_start(void) {
#if PROJECT_SLEEPY
    esp_pm_config_t power = {.max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
                             .min_freq_mhz = 40, .light_sleep_enable = true};
    ESP_ERROR_CHECK(esp_pm_configure(&power));
#endif
    esp_zb_platform_config_t config = {.radio_config.radio_mode = ZB_RADIO_MODE_NATIVE,
                                       .host_config.host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE};
    ESP_ERROR_CHECK(esp_zb_platform_config(&config));
    configASSERT(xTaskCreate(mesh_task, "zigbee", 6144, NULL, 5, NULL) == pdPASS);
}
