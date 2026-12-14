#include "app.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "freertos/task.h"

#if PROJECT_HUB
static void rainbow_task(void *unused) {
    // Feather NeoPixel data is IO9. AHT20 initialization already enables the
    // shared IO20 power rail; never toggle it here and interrupt the sensor.
    rmt_channel_handle_t channel = NULL;
    rmt_encoder_handle_t encoder = NULL;
    bool enabled = false;
    rmt_tx_channel_config_t config = {
        .gpio_num = 9, .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10000000, .mem_block_symbols = 48,
        .trans_queue_depth = 1,
    };
    rmt_copy_encoder_config_t copy = {0};
    esp_err_t err = rmt_new_tx_channel(&config, &channel);
    if (err != ESP_OK) goto done;
    err = rmt_new_copy_encoder(&copy, &encoder);
    if (err != ESP_OK) goto done;
    err = rmt_enable(channel);
    if (err != ESP_OK) goto done;
    enabled = true;

    // Six color transitions, 32 steps each: a dim 9.6-second rainbow cycle.
    const uint8_t colors[7][3] = {
        {32,0,0}, {32,32,0}, {0,32,0}, {0,32,32},
        {0,0,32}, {32,0,32}, {32,0,0},
    };
    unsigned phase = 0;
    bool logged = false;
    for (;;) {
        uint8_t rgb[3];
        unsigned segment = phase / 32, step = phase % 32;
        for (int c = 0; c < 3; c++)
            rgb[c] = (colors[segment][c]*(32-step) + colors[segment+1][c]*step)/32;
        const uint8_t grb[] = {rgb[1], rgb[0], rgb[2]};
        // Entire pixel plus reset fits in hardware memory; radio activity
        // cannot interrupt software bit timing. 100 ns ticks, MSB first.
        rmt_symbol_word_t symbols[25] = {0};
        for (int bit = 0; bit < 24; bit++) {
            bool one = grb[bit/8] & (0x80 >> (bit%8));
            symbols[bit] = (rmt_symbol_word_t){
                .level0 = 1, .duration0 = one ? 9 : 3,
                .level1 = 0, .duration1 = one ? 3 : 9,
            };
        }
        symbols[24] = (rmt_symbol_word_t){.duration0 = 1500, .duration1 = 1500};
        rmt_transmit_config_t transmit = {0};
        err = rmt_transmit(channel, encoder, symbols, sizeof(symbols), &transmit);
        if (err != ESP_OK) break;
        err = rmt_tx_wait_all_done(channel, -1);
        if (err != ESP_OK) break;
        if (!logged) {
            ESP_LOGI("hub_led", "Rainbow active on IO9; peak channel brightness 32/255");
            logged = true;
        }
        phase = (phase + 1) % 192;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
done:
    ESP_LOGE("hub_led", "Rainbow stopped: %s", esp_err_to_name(err));
    if (enabled) rmt_disable(channel);
    if (encoder) rmt_del_encoder(encoder);
    if (channel) rmt_del_channel(channel);
    vTaskDelete(NULL);
}
#endif

void hub_led_start(void) {
#if PROJECT_HUB
    if (xTaskCreate(rainbow_task, "rainbow", 2048, NULL, 1, NULL) != pdPASS)
        ESP_LOGE("hub_led", "Unable to start rainbow task");
#endif
}
