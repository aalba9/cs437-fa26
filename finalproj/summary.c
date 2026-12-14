#include "summary.h"
#include "summary_policy.h"
#include "app.h"
#include "history.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INTERVAL 3600u
#define EXPIRY 7200u
#define RESPONSE_CAP 16384
static struct {
    char text[SUMMARY_LIMIT+1];
    char result[40];
    uint32_t generated, next_attempt, attempts, failures, latency_ms, prompt_tokens, completion_tokens;
    int http_status;
    double cost;
    bool cost_known, busy;
} cloud;
static nvs_handle_t storage;
static bool storage_ready;

static bool fresh(const node_state_t *node, uint32_t up) {
    return node->used && node->seen_this_boot && node->latest.hub_boot == app.boot &&
        up >= node->latest.hub_uptime && up-node->latest.hub_uptime+node->latest.sample.age_s <= 120 &&
        (node->latest.sample.flags & SAMPLE_VALID);
}
// Compare the first and last five minutes of the hour. Arrival order can
// differ from measurement order during replay and after flash wrap.
typedef struct {
    int32_t temperature, humidity, count;
} window_t;
typedef struct {
    app_state_t snapshot;
    uint32_t now;
    window_t earlier[MAX_NODES], recent[MAX_NODES];
} context_t;
static bool trend(const record_t *record, void *argument) {
    context_t *ctx = argument;
    if (!(record->sample.flags & SAMPLE_VALID)) return true;
    uint32_t when = record_epoch(record);
    if (!when || when > ctx->now) return true;
    uint32_t age = ctx->now - when;
    if (age >= 3600 || (age >= 300 && age < 3300)) return true;
    for (int i=0; i<MAX_NODES; i++) {
        const node_state_t *node = &ctx->snapshot.nodes[i];
        if (!node->used || memcmp(record->sample.node, node->latest.sample.node, 6)) continue;
        window_t *w = age < 300 ? &ctx->recent[i] : &ctx->earlier[i];
        w->temperature += record->sample.temperature_centi;
        w->humidity += record->sample.humidity_centi;
        w->count++;
        break;
    }
    return true;
}
static const char *direction(double change, int threshold) {
    return change >= threshold ? "up" : change <= -threshold ? "down" : "steady";
}
static char *request_body(void) {
    context_t ctx = {.now=epoch_s()};
    xSemaphoreTake(state_mutex, portMAX_DELAY); ctx.snapshot=app; xSemaphoreGive(state_mutex);
    if (history_visit(trend, &ctx) != ESP_OK) return NULL;
    cJSON *inputs = cJSON_CreateArray();
    if (!inputs) return NULL;
    for (int i=0; i<MAX_NODES; i++) {
        const window_t *a=&ctx.earlier[i], *b=&ctx.recent[i];
        if (!fresh(&ctx.snapshot.nodes[i], uptime_s()) || a->count < 3 || b->count < 3) continue;
        // Compare means in hundredths, ignoring changes below 0.25 C or 1 RH point.
        double temp = (double)b->temperature/b->count - (double)a->temperature/a->count;
        double rh = (double)b->humidity/b->count - (double)a->humidity/a->count;
        cJSON *entry = cJSON_CreateObject();
        if (!entry || !cJSON_AddStringToObject(entry,"location",sensor_location(&ctx.snapshot.nodes[i].latest.sample)) ||
            !cJSON_AddStringToObject(entry,"temperature",direction(temp,25)) ||
            !cJSON_AddStringToObject(entry,"humidity",direction(rh,100)) ||
            !cJSON_AddItemToArray(inputs,entry)) {
            cJSON_Delete(entry);
            cJSON_Delete(inputs);
            return NULL;
        }
    }
    if (!cJSON_GetArraySize(inputs)) { cJSON_Delete(inputs); return NULL; }
    char *input=cJSON_PrintUnformatted(inputs); cJSON_Delete(inputs);
    if (!input) return NULL;
    cJSON *body=cJSON_CreateObject();
    cJSON_AddStringToObject(body,"model",PROJECT_OPENROUTER_MODEL);
    cJSON_AddNumberToObject(body,"max_tokens",4096);
    cJSON *reason=cJSON_AddObjectToObject(body,"reasoning");
    cJSON_AddStringToObject(reason,"effort","medium");
    cJSON_AddBoolToObject(reason,"exclude",true);
    cJSON *provider=cJSON_AddObjectToObject(body,"provider");
    cJSON_AddBoolToObject(provider,"require_parameters",true);
    cJSON *messages=cJSON_AddArrayToObject(body,"messages");
    cJSON *system=cJSON_CreateObject(); cJSON_AddItemToArray(messages,system);
    cJSON_AddStringToObject(system,"role","system");
    cJSON_AddStringToObject(system,"content",
        "Write one short past-tense sentence about the past hour. Aim for 6-8 words. "
        "Name the location of the change. If locations disagree, compare just ONE metric, "
        "preferring temperature when it differs. Example: The bedroom warmed while the living room cooled. "
        "Say indoors only if both rooms agree on that metric. If all trends match, combine them. "
        "Example: Temperature and humidity held steady indoors and outdoors. "
        "Use only given locations and trends. No numbers, semicolons, advice, causes or extra text. "
        "Hard limit 10 words and 120 printable ASCII characters.");
    cJSON *user=cJSON_CreateObject(); cJSON_AddItemToArray(messages,user);
    cJSON_AddStringToObject(user,"role","user"); cJSON_AddStringToObject(user,"content",input);
    free(input);
    char *encoded=cJSON_PrintUnformatted(body); cJSON_Delete(body); return encoded;
}
static void call_model(char *body) {
    char authorization[sizeof(PROJECT_OPENROUTER_KEY)+8];
    snprintf(authorization,sizeof(authorization),"Bearer %s",PROJECT_OPENROUTER_KEY);
    esp_http_client_config_t config={.url="https://openrouter.ai/api/v1/chat/completions",
        .method=HTTP_METHOD_POST, .crt_bundle_attach=esp_crt_bundle_attach, .timeout_ms=15000,
        .buffer_size=2048, .disable_auto_redirect=true};
    esp_http_client_handle_t client=esp_http_client_init(&config);
    char *response=calloc(1,RESPONSE_CAP+1);
    int64_t start=esp_timer_get_time();
    const char *result="transport_error", *text=NULL;
    int status=0;
    cJSON *parsed=NULL;
    if (!client || !response) { result="out_of_memory"; goto done; }
    esp_http_client_set_header(client,"Authorization",authorization);
    esp_http_client_set_header(client,"Content-Type","application/json");
    esp_http_client_set_header(client,"X-Title","CS437 Climate Mesh");
    int length=strlen(body);
    if (esp_http_client_open(client,length) != ESP_OK) goto done;
    for (int sent=0; sent<length;) {
        int n=esp_http_client_write(client,body+sent,length-sent);
        if (n<=0 || esp_timer_get_time()-start>45000000) goto done;
        sent+=n;
    }
    if (esp_http_client_fetch_headers(client)<0) goto done;
    status=esp_http_client_get_status_code(client);
    if (status!=200) { result="http_error"; goto done; }
    int used=0;
    while (!esp_http_client_is_complete_data_received(client)) {
        if (esp_timer_get_time()-start>45000000) { result="timeout"; goto done; }
        if (used==RESPONSE_CAP) { result="response_too_large"; goto done; }
        int n=esp_http_client_read(client,response+used,RESPONSE_CAP-used);
        if (n<0) goto done;
        if (n==0 && !esp_http_client_is_complete_data_received(client)) goto done;
        used+=n;
    }
    parsed=cJSON_Parse(response);
    result=summary_response_valid(parsed,&text)?"ok":"rejected_output";
done:
    if (client) esp_http_client_cleanup(client);
    memset(authorization,0,sizeof(authorization));
    uint32_t generated=epoch_s();
    xSemaphoreTake(state_mutex,portMAX_DELAY);
    cloud.busy=false;
    cloud.http_status=status;
    cloud.latency_ms=(esp_timer_get_time()-start)/1000;
    snprintf(cloud.result,sizeof(cloud.result),"%s",result);
    const cJSON *usage=cJSON_GetObjectItemCaseSensitive(parsed,"usage");
    const cJSON *prompt=cJSON_GetObjectItemCaseSensitive(usage,"prompt_tokens");
    const cJSON *completion=cJSON_GetObjectItemCaseSensitive(usage,"completion_tokens");
    const cJSON *cost=cJSON_GetObjectItemCaseSensitive(usage,"cost");
    cloud.prompt_tokens=cJSON_IsNumber(prompt)?prompt->valuedouble:0;
    cloud.completion_tokens=cJSON_IsNumber(completion)?completion->valuedouble:0;
    cloud.cost_known=cJSON_IsNumber(cost); cloud.cost=cloud.cost_known?cost->valuedouble:0;
    if (text) { snprintf(cloud.text,sizeof(cloud.text),"%s",text); cloud.generated=generated; }
    else { cloud.failures++; cloud.generated=0; cloud.text[0]=0; }
    xSemaphoreGive(state_mutex);
    // Do not log the request, authorization, raw response, or reasoning fields.
    ESP_LOGI("summary","result=%s http=%d latency_ms=%lu",result,status,(unsigned long)cloud.latency_ms);
    if (storage_ready) {
        nvs_set_str(storage,"text",text?text:""); nvs_set_u32(storage,"generated",text?generated:0);
        nvs_commit(storage);
    }
    cJSON_Delete(parsed); free(response);
}
static void summary_task(void *unused) {
    storage_ready=nvs_open("cloud",NVS_READWRITE,&storage)==ESP_OK;
    uint32_t next=0, generated=0;
    char saved[SUMMARY_LIMIT+1]={0}; size_t size=sizeof(saved);
    if (storage_ready) {
        nvs_get_u32(storage,"next",&next); nvs_get_u32(storage,"generated",&generated);
        nvs_get_str(storage,"text",saved,&size);
    }
    xSemaphoreTake(state_mutex,portMAX_DELAY);
    cloud.next_attempt=next;
    if (summary_text_valid(saved)) { strcpy(cloud.text,saved); cloud.generated=generated; }
    strcpy(cloud.result,"waiting");
    xSemaphoreGive(state_mutex);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        uint32_t now=epoch_s();
        xSemaphoreTake(state_mutex,portMAX_DELAY); bool wifi=app.wifi_connected; xSemaphoreGive(state_mutex);
        if (!PROJECT_OPENROUTER_KEY[0] || !wifi || !now || uptime_s()<60 || now<next) continue;
        char *body=request_body();
        // Wait for both windows without rescanning flash every two seconds.
        if (!body) { vTaskDelay(pdMS_TO_TICKS(58000)); continue; }
        // Commit the next allowed request before sending so reboots cannot create a retry storm.
        next=now+INTERVAL;
        if (!storage_ready || nvs_set_u32(storage,"next",next)!=ESP_OK || nvs_commit(storage)!=ESP_OK) {
            free(body);
            xSemaphoreTake(state_mutex,portMAX_DELAY); strcpy(cloud.result,"rate_limit_storage_error"); xSemaphoreGive(state_mutex);
            continue;
        }
        xSemaphoreTake(state_mutex,portMAX_DELAY);
        cloud.next_attempt=next; cloud.attempts++; cloud.busy=true;
        xSemaphoreGive(state_mutex);
        call_model(body); free(body);
    }
}
esp_err_t summary_http(httpd_req_t *request) {
    uint32_t now=epoch_s();
    cJSON *object=cJSON_CreateObject();
    if (!object) return httpd_resp_send_err(request,HTTPD_500_INTERNAL_SERVER_ERROR,"Out of memory");
    xSemaphoreTake(state_mutex,portMAX_DELAY);
    unsigned live=0;
    for (int i=0;i<MAX_NODES;i++) if (fresh(&app.nodes[i],uptime_s())) live++;
    bool active=PROJECT_OPENROUTER_KEY[0] && now && cloud.generated && now>=cloud.generated && now-cloud.generated<EXPIRY && live>0;
    char fallback[121];
    snprintf(fallback,sizeof(fallback),live?"%u sensor%s reporting. Latest measurements are shown below.":"Waiting for fresh sensor measurements.",live,live==1?"":"s");
    cJSON_AddStringToObject(object,"text",active?cloud.text:fallback);
    cJSON_AddStringToObject(object,"source",active?"ai":"local");
    cJSON_AddStringToObject(object,"model",PROJECT_OPENROUTER_MODEL);
    cJSON_AddStringToObject(object,"reasoning_effort","medium");
    cJSON_AddStringToObject(object,"last_result",PROJECT_OPENROUTER_KEY[0]?cloud.result:"disabled");
    cJSON_AddBoolToObject(object,"busy",cloud.busy);
    cJSON_AddNumberToObject(object,"generated_at",active?cloud.generated:0);
    cJSON_AddNumberToObject(object,"expires_at",active?cloud.generated+EXPIRY:0);
    cJSON_AddNumberToObject(object,"next_attempt_at",cloud.next_attempt);
    cJSON_AddNumberToObject(object,"attempts_this_boot",cloud.attempts);
    cJSON_AddNumberToObject(object,"failures_this_boot",cloud.failures);
    cJSON_AddNumberToObject(object,"last_http_status",cloud.http_status);
    cJSON_AddNumberToObject(object,"latency_ms",cloud.latency_ms);
    cJSON_AddNumberToObject(object,"prompt_tokens",cloud.prompt_tokens);
    cJSON_AddNumberToObject(object,"completion_tokens",cloud.completion_tokens);
    if (cloud.cost_known) cJSON_AddNumberToObject(object,"cost_usd",cloud.cost); else cJSON_AddNullToObject(object,"cost_usd");
    xSemaphoreGive(state_mutex);
    char *body=cJSON_PrintUnformatted(object); cJSON_Delete(object);
    if (!body) return httpd_resp_send_err(request,HTTPD_500_INTERNAL_SERVER_ERROR,"Out of memory");
    httpd_resp_set_type(request,"application/json"); httpd_resp_set_hdr(request,"Cache-Control","no-store");
    esp_err_t err=httpd_resp_sendstr(request,body); free(body); return err;
}
void summary_start(void) { configASSERT(xTaskCreate(summary_task,"summary",8192,NULL,2,NULL)==pdPASS); }
