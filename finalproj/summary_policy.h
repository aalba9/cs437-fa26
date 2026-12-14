#pragma once
#include <stdbool.h>
#include "cJSON.h"
#define SUMMARY_LIMIT 120
bool summary_text_valid(const char *text);
bool summary_response_valid(const cJSON *response, const char **text);
