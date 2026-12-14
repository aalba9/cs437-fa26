#pragma once
#include "esp_http_server.h"
void summary_start(void);
esp_err_t summary_http(httpd_req_t *request);
