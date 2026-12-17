/*
 * Text-to-speech over OpenAI's /v1/audio/speech: POST the reply text, read
 * the MP3 back as it streams. muse_tts_openai_register() makes it the
 * session's muse_tts.h provider when an API key is set.
 *
 * The fetch runs on its own task (stack in PSRAM; mbedTLS allocates from
 * PSRAM too), so a slow API never stalls the session's socket loop. A
 * generation counter makes cancel and restart cheap: the worker checks it
 * between chunks and gives up as soon as its request is stale, and the
 * reader only returns bytes that belong to the current generation.
 */
#include "muse_tts.h"

#include <stdatomic.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "muse_tts";

#define TTS_URL "https://api.openai.com/v1/audio/speech"
#define TTS_TEXT_MAX 4096           /* the API's input limit, in characters */
#define TTS_RING_BYTES (64 * 1024)  /* ~8 s of 64 kbps MP3 between the API and the decoder */
#define TTS_CHUNK 2048
#define TTS_TIMEOUT_MS 20000
#define TTS_STACK 8192

static SemaphoreHandle_t s_lock;
static StreamBufferHandle_t s_ring;
static TaskHandle_t s_task;
static char *s_text;                /* the pending request's text, under s_lock */
static uint8_t *s_chunk;

static atomic_uint s_gen;           /* bumped by start and cancel */
static atomic_uint s_ring_gen;      /* whose bytes the ring holds */
static atomic_uint s_state_gen;     /* whose outcome s_state is */
static atomic_int s_state;

static bool openai_available(void)
{
    return CONFIG_MUSE_TTS_OPENAI_API_KEY[0] != '\0';
}

static bool stale(unsigned gen)
{
    return atomic_load(&s_gen) != gen;
}

static void finish(unsigned gen, muse_tts_state_t st)
{
    if (stale(gen)) return;
    atomic_store(&s_state, st);
    atomic_store(&s_state_gen, gen);
}

/* Pushes `n` bytes into the ring, waiting for room. False once stale. */
static bool push(unsigned gen, const uint8_t *p, size_t n)
{
    while (n) {
        if (stale(gen)) return false;
        size_t sent = xStreamBufferSend(s_ring, p, n, pdMS_TO_TICKS(100));
        p += sent;
        n -= sent;
    }
    return true;
}

static char *request_body(const char *text)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "model", CONFIG_MUSE_TTS_OPENAI_MODEL);
    cJSON_AddStringToObject(o, "voice", CONFIG_MUSE_TTS_OPENAI_VOICE);
    cJSON_AddStringToObject(o, "input", text);
    cJSON_AddStringToObject(o, "response_format", "mp3");
    if (CONFIG_MUSE_TTS_OPENAI_INSTRUCTIONS[0]) {
        cJSON_AddStringToObject(o, "instructions", CONFIG_MUSE_TTS_OPENAI_INSTRUCTIONS);
    }
    char *body = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return body;
}

static void fetch(unsigned gen, const char *text)
{
    int64_t t0 = esp_timer_get_time();
    char *body = request_body(text);
    if (!body) {
        ESP_LOGW(TAG, "out of memory for the request");
        finish(gen, MUSE_TTS_FAILED);
        return;
    }
    esp_http_client_config_t cfg = {
        .url = TTS_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = TTS_TIMEOUT_MS,
        .buffer_size = TTS_CHUNK,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = true,
    };
    /* esp_http_client logs request headers at debug level; keep the API
     * key off the serial log (re-checked per request, since a global
     * esp_log_level_set("*", ...) elsewhere can undo it). */
    if (esp_log_level_get("HTTP_CLIENT") > ESP_LOG_INFO) esp_log_level_set("HTTP_CLIENT", ESP_LOG_INFO);
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        cJSON_free(body);
        finish(gen, MUSE_TTS_FAILED);
        return;
    }
    static char auth[sizeof("Bearer ") + sizeof(CONFIG_MUSE_TTS_OPENAI_API_KEY)];
    snprintf(auth, sizeof(auth), "Bearer %s", CONFIG_MUSE_TTS_OPENAI_API_KEY);
    esp_http_client_set_header(c, "Authorization", auth);
    esp_http_client_set_header(c, "Content-Type", "application/json");
    esp_http_client_set_header(c, "Accept", "audio/mpeg");

    size_t body_len = strlen(body);
    muse_tts_state_t outcome = MUSE_TTS_FAILED;
    size_t total = 0;
    int64_t first_us = 0;
    int status = 0;
    esp_err_t err = esp_http_client_open(c, (int)body_len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "connect failed: %s", esp_err_to_name(err));
        goto out;
    }
    if (esp_http_client_write(c, body, (int)body_len) != (int)body_len) {
        ESP_LOGW(TAG, "request write failed");
        goto out;
    }
    if (esp_http_client_fetch_headers(c) < 0) {
        ESP_LOGW(TAG, "no response headers");
        goto out;
    }
    status = esp_http_client_get_status_code(c);
    if (status != 200) {
        /* The error body is JSON with a message; it never echoes the key. */
        int n = esp_http_client_read(c, (char *)s_chunk, 300);
        ESP_LOGW(TAG, "HTTP %d: %.*s", status, n > 0 ? n : 0, (const char *)s_chunk);
        goto out;
    }
    for (;;) {
        if (stale(gen)) goto out;
        int n = esp_http_client_read(c, (char *)s_chunk, TTS_CHUNK);
        if (n < 0) {
            ESP_LOGW(TAG, "read failed after %u bytes", (unsigned)total);
            outcome = total ? MUSE_TTS_DONE : MUSE_TTS_FAILED;   /* play what arrived */
            goto out;
        }
        if (n == 0) {
            if (esp_http_client_is_complete_data_received(c)) break;
            continue;   /* esp_http_client returns 0 between chunks of a chunked body */
        }
        if (!first_us) first_us = esp_timer_get_time();
        if (!push(gen, s_chunk, (size_t)n)) goto out;
        total += (size_t)n;
    }
    outcome = total ? MUSE_TTS_DONE : MUSE_TTS_FAILED;
    ESP_LOGI(TAG, "%u chars -> %u bytes of MP3, first audio %lld ms, done %lld ms", (unsigned)strlen(text),
             (unsigned)total, first_us ? (long long)((first_us - t0) / 1000) : -1LL,
             (long long)((esp_timer_get_time() - t0) / 1000));
out:
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    cJSON_free(body);
    finish(gen, outcome);
}

static void tts_task(void *arg)
{
    (void)arg;
    char *text = heap_caps_malloc(TTS_TEXT_MAX + 1, MALLOC_CAP_SPIRAM);
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        unsigned gen = atomic_load(&s_gen);
        bool have = s_text && s_text[0] && text;
        if (have) strlcpy(text, s_text, TTS_TEXT_MAX + 1);
        xSemaphoreGive(s_lock);
        if (!have) continue;
        /* Nothing else sends to or waits on the ring, so the reset succeeds;
         * the reader ignores it until s_ring_gen says it's this request's. */
        xStreamBufferReset(s_ring);
        atomic_store(&s_ring_gen, gen);
        fetch(gen, text);
    }
}

static bool init_once(void)
{
    if (s_task) return true;
    s_lock = xSemaphoreCreateMutex();
    s_ring = xStreamBufferCreateWithCaps(TTS_RING_BYTES, 1, MALLOC_CAP_SPIRAM);
    s_text = heap_caps_malloc(TTS_TEXT_MAX + 1, MALLOC_CAP_SPIRAM);
    s_chunk = heap_caps_malloc(TTS_CHUNK, MALLOC_CAP_SPIRAM);
    if (!s_lock || !s_ring || !s_text || !s_chunk) {
        ESP_LOGE(TAG, "out of memory");
        return false;
    }
    s_text[0] = '\0';
    atomic_store(&s_state, MUSE_TTS_IDLE);
    if (xTaskCreatePinnedToCoreWithCaps(tts_task, "muse_tts", TTS_STACK, NULL, 4, &s_task, tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        s_task = NULL;
        ESP_LOGE(TAG, "task create failed");
        return false;
    }
    return true;
}

static bool openai_start(const char *text)
{
    if (!openai_available() || !text || !text[0] || !init_once()) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_text, text, TTS_TEXT_MAX + 1);
    atomic_fetch_add(&s_gen, 1);
    xSemaphoreGive(s_lock);
    xTaskNotifyGive(s_task);
    return true;
}

static size_t openai_read(uint8_t *buf, size_t len)
{
    if (!s_ring || atomic_load(&s_ring_gen) != atomic_load(&s_gen)) return 0;
    return xStreamBufferReceive(s_ring, buf, len, 0);
}

static muse_tts_state_t openai_state(void)
{
    if (!s_task) return MUSE_TTS_IDLE;
    unsigned gen = atomic_load(&s_gen);
    if (atomic_load(&s_state_gen) == gen) return (muse_tts_state_t)atomic_load(&s_state);
    return s_text && s_text[0] ? MUSE_TTS_RUNNING : MUSE_TTS_IDLE;
}

static void openai_cancel(void)
{
    if (!s_task) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_text[0] = '\0';
    atomic_fetch_add(&s_gen, 1);
    xSemaphoreGive(s_lock);
}

/* Registers this client as the session's muse_tts.h provider, if a key is set. */
void muse_tts_openai_register(void)
{
    static const muse_tts_provider_t provider = {
        .start = openai_start, .read = openai_read, .state = openai_state, .cancel = openai_cancel,
    };
    if (openai_available()) {
        muse_tts_set_provider(&provider);
        ESP_LOGI(TAG, "speaking replies with OpenAI TTS");
    }
}
