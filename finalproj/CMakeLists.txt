idf_component_register(
    SRCS "main.c" "aht20.c" "protocol.c" "history.c" "mesh.c" "dashboard.c" "summary.c" "summary_policy.c" "hub_led.c"
    INCLUDE_DIRS "." "${PROJECT_CONFIG_DIR}"
    REQUIRES esp_pm esp_driver_i2c esp_driver_gpio esp_driver_rmt esp_wifi esp_http_server esp_netif
             esp_event esp_timer esp_partition nvs_flash esp_system esp_coex lwip esp_http_client mbedtls json
    EMBED_TXTFILES "web/index.html" "web/app.js" "web/style.css")
