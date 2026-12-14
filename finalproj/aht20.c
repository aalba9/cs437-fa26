#include "app.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "freertos/task.h"
#include "esp_check.h"

static i2c_master_dev_handle_t sensor;
static const char *TAG = "aht20";

esp_err_t aht20_init(void) {
    // Feather schematic: STEMMA QT/NeoPixel LDO enable is IO20, active high.
    gpio_config_t power = {.pin_bit_mask = 1ULL << 20, .mode = GPIO_MODE_OUTPUT};
    ESP_RETURN_ON_ERROR(gpio_config(&power), TAG, "power GPIO");
#if PROJECT_SLEEPY
    // Keep the rail enable driven during automatic sleep, including conversion delays.
    ESP_RETURN_ON_ERROR(gpio_sleep_sel_dis(20), TAG, "retain power GPIO");
    ESP_RETURN_ON_ERROR(gpio_set_level(20, 0), TAG, "sensor off");
#else
    ESP_RETURN_ON_ERROR(gpio_set_level(20, 1), TAG, "sensor power");
    vTaskDelay(pdMS_TO_TICKS(100));
#endif
    i2c_master_bus_config_t config = {
        .i2c_port = I2C_NUM_0, .sda_io_num = 19, .scl_io_num = 18,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = false,
    };
    i2c_master_bus_handle_t bus;
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&config, &bus), TAG, "I2C bus");
    i2c_device_config_t device = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x38, .scl_speed_hz = 100000};
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &device, &sensor), TAG, "AHT20 device");
    return ESP_OK;
}

static uint8_t crc8(const uint8_t *bytes, int n) {
    uint8_t crc = 0xff;
    while (n--) {
        crc ^= *bytes++;
        for (int bit = 0; bit < 8; bit++) crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
    }
    return crc;
}

static esp_err_t measure(int16_t *temperature, uint16_t *humidity) {
    uint8_t status;
    // Recheck calibration on every read so hot-plugged sensors recover.
    ESP_RETURN_ON_ERROR(i2c_master_receive(sensor, &status, 1, 100), TAG, "status");
    if (!(status & 0x08)) {
        const uint8_t init[] = {0xbe, 0x08, 0x00};
        ESP_RETURN_ON_ERROR(i2c_master_transmit(sensor, init, sizeof(init), 100), TAG, "calibration");
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    const uint8_t trigger[] = {0xac, 0x33, 0x00};
    ESP_RETURN_ON_ERROR(i2c_master_transmit(sensor, trigger, sizeof(trigger), 100), TAG, "trigger");
    uint8_t data[7];
    for (int attempt = 0; attempt < 6; attempt++) {
        vTaskDelay(pdMS_TO_TICKS(attempt ? 20 : 80));
        ESP_RETURN_ON_ERROR(i2c_master_receive(sensor, data, sizeof(data), 100), TAG, "measurement");
        if (data[0] & 0x80) continue;
        if (!(data[0] & 0x08)) return ESP_ERR_INVALID_STATE;
        if (crc8(data, 6) != data[6]) return ESP_ERR_INVALID_CRC;
        uint32_t raw_h = ((uint32_t)data[1] << 12) | ((uint32_t)data[2] << 4) | (data[3] >> 4);
        uint32_t raw_t = ((uint32_t)(data[3] & 0x0f) << 16) | ((uint32_t)data[4] << 8) | data[5];
        *humidity = (uint16_t)(((uint64_t)raw_h * 10000 + 524288) >> 20);
        *temperature = (int16_t)((((int64_t)raw_t * 20000 + 524288) >> 20) - 5000);
        return ESP_OK;
    }
    return ESP_ERR_TIMEOUT;
}

esp_err_t aht20_read(int16_t *temperature, uint16_t *humidity) {
#if PROJECT_SLEEPY
    ESP_RETURN_ON_ERROR(gpio_set_level(20, 1), TAG, "sensor on");
    vTaskDelay(pdMS_TO_TICKS(110));
#endif
    esp_err_t result = measure(temperature, humidity);
#if PROJECT_SLEEPY
    ESP_RETURN_ON_ERROR(gpio_set_level(20, 0), TAG, "sensor off");
#endif
    return result;
}
