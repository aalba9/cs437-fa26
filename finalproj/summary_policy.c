#include "summary_policy.h"
#include <string.h>

bool summary_text_valid(const char *text) {
    if (!text) return false;
    size_t length = strlen(text);
    if (!length || length > SUMMARY_LIMIT || text[0] == ' ' || text[length-1] == ' ') return false;
    unsigned words = 0;
    bool in_word = false;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p < 32 || *p > 126 || *p == '<' || *p == '>') return false;
        if ((*p >= '0' && *p <= '9') || *p == '%') return false;
        if (*p != ' ' && !in_word) words++;
        in_word = *p != ' ';
    }
    return words > 0 && words <= 10;
}
bool summary_response_valid(const cJSON *response, const char **text) {
    *text = NULL;
    if (!cJSON_IsObject(response) || cJSON_HasObjectItem(response, "error")) return false;
    const cJSON *choice = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(response, "choices"), 0);
    const cJSON *finish = cJSON_GetObjectItemCaseSensitive(choice, "finish_reason");
    const cJSON *content = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(choice, "message"), "content");
    if (!cJSON_IsString(finish) || strcmp(finish->valuestring, "stop") || !cJSON_IsString(content)) return false;
    if (!summary_text_valid(content->valuestring)) return false;
    *text = content->valuestring;
    return true;
}
