#include "speaker_output.h"
#include "speaker_pcm.h"
#include "wake_voice.h"
#include "esp_timer.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "sdkconfig.h"
#include "driver/i2s_std.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_opus_dec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define PCM_SAMPLES (48000 * 120 / 1000)
#define WRITE_FRAMES 240
#define AUDIO_QUEUE_DEPTH 128

static const char *TAG = "SPEAKER";
static SemaphoreHandle_t s_lock;
static QueueHandle_t s_queue;
static i2s_chan_handle_t s_tx;
static int16_t *s_pcm, *s_stereo;
typedef struct { unsigned epoch; uint8_t *data; size_t size; bool tone; } packet_t;
static struct {
    bool initialized, powered, accepting, running, playing, muted;
    unsigned epoch, pending, rate, frame_ms, volume;
    unsigned received, decoded, dropped, errors, tests, stack_free;
    uint64_t output_frames;
    esp_err_t last_error;
} s;

static bool busy_locked(void)
{
    return s.accepting || s.pending || s.running || s.playing;
}

static bool snapshot(unsigned epoch, unsigned *volume, bool *muted)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool live = epoch == s.epoch && s.powered;
    if (volume) *volume = s.volume;
    if (muted) *muted = s.muted;
    xSemaphoreGive(s_lock);
    return live;
}

static void error(esp_err_t err)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.last_error = err;
    ++s.errors;
    xSemaphoreGive(s_lock);
    ESP_LOGW(TAG, "Playback error: %s", esp_err_to_name(err));
}

/* Called only by the playback task. I2S owns its DMA buffers; the caller can
 * reuse its PCM buffer after write returns. Writes are limited to 5ms chunks. */
static esp_err_t write_frames(unsigned epoch, size_t frames)
{
    if (!snapshot(epoch, NULL, NULL)) return ESP_ERR_INVALID_STATE;
    size_t bytes = frames * 2 * sizeof(int16_t), written = 0;
    esp_err_t err = i2s_channel_write(s_tx, s_stereo, bytes, &written, 200);
    if (err == ESP_OK && written != bytes) err = ESP_ERR_INVALID_SIZE;
    if (err == ESP_OK) {
        wake_voice_reference(s_stereo, frames, esp_timer_get_time());
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s.output_frames += frames;
        xSemaphoreGive(s_lock);
    }
    return err;
}

static void disable_output(bool *running)
{
    if (*running) i2s_channel_disable(s_tx);
    *running = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.running = s.playing = false;
    xSemaphoreGive(s_lock);
}

/* DMA is 8*5ms deep. Feed 100ms of silence before disabling the clocks so
 * the final spoken syllable leaves the DMA queue before busy becomes false. */
static void drain_output(unsigned epoch, bool *running)
{
    memset(s_stereo, 0, WRITE_FRAMES * 2 * sizeof(int16_t));
    for (unsigned i = 0; i < 20 && snapshot(epoch, NULL, NULL); ++i) {
        esp_err_t err = write_frames(epoch, WRITE_FRAMES);
        if (err != ESP_OK) { if (err != ESP_ERR_INVALID_STATE) error(err); break; }
    }
    disable_output(running);
}

static esp_opus_dec_frame_duration_t frame_duration(unsigned ms)
{
    switch (ms) {
    case 5: return ESP_OPUS_DEC_FRAME_DURATION_5_MS;
    case 10: return ESP_OPUS_DEC_FRAME_DURATION_10_MS;
    case 20: return ESP_OPUS_DEC_FRAME_DURATION_20_MS;
    case 40: return ESP_OPUS_DEC_FRAME_DURATION_40_MS;
    case 60: return ESP_OPUS_DEC_FRAME_DURATION_60_MS;
    case 80: return ESP_OPUS_DEC_FRAME_DURATION_80_MS;
    case 100: return ESP_OPUS_DEC_FRAME_DURATION_100_MS;
    case 120: return ESP_OPUS_DEC_FRAME_DURATION_120_MS;
    default: return ESP_OPUS_DEC_FRAME_DURATION_INVALID;
    }
}

static esp_err_t play_tone(unsigned epoch)
{
    static const unsigned frequencies[] = {660, 880, 1046};
    for (unsigned note = 0; note < 3; ++note) {
        for (unsigned position = 0; position < SPEAKER_RATE / 5; position += WRITE_FRAMES) {
            unsigned volume; bool muted;
            if (!snapshot(epoch, &volume, &muted)) return ESP_ERR_INVALID_STATE;
            for (unsigned i = 0; i < WRITE_FRAMES; ++i) {
                unsigned index = position + i;
                /* 120ms note + 80ms silence, 5ms ramps at both ends. */
                float envelope = index < 5760 ? 1.0f : 0.0f;
                if (index < 240) envelope *= index / 240.0f;
                else if (index > 5520 && index < 5760) envelope *= (5760 - index) / 240.0f;
                int16_t value = muted ? 0 : (int16_t)(6000.0f * envelope * volume / 100.0f *
                    sinf(6.28318530718f * frequencies[note] * index / SPEAKER_RATE));
                s_stereo[2*i] = s_stereo[2*i+1] = value;
            }
            esp_err_t err = write_frames(epoch, WRITE_FRAMES);
            if (err != ESP_OK) return err;
        }
    }
    return ESP_OK;
}

static void playback_task(void *argument)
{
    (void)argument;
    void *decoder = NULL;
    bool running = false;
    unsigned epoch = 0;
    speaker_resampler_t resampler = {0};
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        unsigned current = s.epoch, rate = s.rate, frame_ms = s.frame_ms;
        bool powered = s.powered, finished = !s.accepting && !s.pending;
        xSemaphoreGive(s_lock);
        if (current != epoch || !powered) {
            disable_output(&running);
            if (decoder) { esp_opus_dec_close(decoder); decoder = NULL; }
            memset(&resampler, 0, sizeof(resampler));
            epoch = current;
        } else if (finished && running) drain_output(epoch, &running);

        packet_t packet;
        if (xQueueReceive(s_queue, &packet, pdMS_TO_TICKS(20)) != pdTRUE) continue;
        if (!snapshot(packet.epoch, NULL, NULL)) { free(packet.data); continue; }
        /* Begin/cancel may occur while waiting in xQueueReceive. */
        if (packet.epoch != epoch) {
            disable_output(&running);
            if (decoder) { esp_opus_dec_close(decoder); decoder = NULL; }
            memset(&resampler, 0, sizeof(resampler));
            epoch = packet.epoch;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        rate = s.rate; frame_ms = s.frame_ms;
        xSemaphoreGive(s_lock);
        esp_err_t err = ESP_OK;
        if (!running) {
            /* Preload zero data so re-enabling cannot replay stale DMA audio. */
            memset(s_stereo, 0, WRITE_FRAMES * 2 * sizeof(int16_t));
            size_t loaded;
            for (unsigned i = 0; i < 8; ++i) {
                err = i2s_channel_preload_data(s_tx, s_stereo,
                    WRITE_FRAMES * 2 * sizeof(int16_t), &loaded);
                if (err != ESP_OK) break;
            }
            if (err == ESP_OK) err = i2s_channel_enable(s_tx);
            running = err == ESP_OK;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s.running = running;
        s.playing = running;
        xSemaphoreGive(s_lock);
        if (err == ESP_OK && packet.tone) err = play_tone(epoch);
        else if (err == ESP_OK) {
            if (!decoder) {
                esp_opus_dec_cfg_t config = ESP_OPUS_DEC_CONFIG_DEFAULT();
                config.sample_rate = rate; config.channel = 1;
                config.frame_duration = frame_duration(frame_ms);
                if (esp_opus_dec_open(&config, sizeof(config), &decoder) != ESP_AUDIO_ERR_OK)
                    err = ESP_FAIL;
            }
            if (err == ESP_OK) {
                esp_audio_dec_in_raw_t raw = {.buffer = packet.data, .len = packet.size};
                esp_audio_dec_out_frame_t frame = {.buffer = (uint8_t *)s_pcm,
                    .len = PCM_SAMPLES * sizeof(int16_t)};
                esp_audio_dec_info_t info = {0};
                if (esp_opus_dec_decode(decoder, &raw, &frame, &info) != ESP_AUDIO_ERR_OK ||
                    raw.consumed != packet.size || !frame.decoded_size ||
                    frame.decoded_size > frame.len || frame.decoded_size % 2 ||
                    info.channel != 1 || info.bits_per_sample != 16 || info.sample_rate != rate)
                    err = ESP_FAIL;
                else {
                    unsigned factor = SPEAKER_RATE / rate;
                    size_t samples = frame.decoded_size / sizeof(int16_t);
                    for (size_t position = 0; position < samples && err == ESP_OK;) {
                        unsigned volume; bool muted;
                        if (!snapshot(epoch, &volume, &muted)) { err = ESP_ERR_INVALID_STATE; break; }
                        size_t take = samples - position;
                        if (take > WRITE_FRAMES / factor) take = WRITE_FRAMES / factor;
                        size_t frames = speaker_pcm_render(&resampler, s_pcm + position, take,
                            rate, volume, muted, s_stereo, WRITE_FRAMES);
                        err = frames ? write_frames(epoch, frames) : ESP_ERR_INVALID_SIZE;
                        position += take;
                    }
                    if (err == ESP_OK) {
                        xSemaphoreTake(s_lock, portMAX_DELAY); ++s.decoded; xSemaphoreGive(s_lock);
                    }
                }
            }
        }
        free(packet.data);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) error(err);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (packet.epoch == s.epoch && s.pending) --s.pending;
        s.stack_free = uxTaskGetStackHighWaterMark(NULL);
        xSemaphoreGive(s_lock);
        if (err != ESP_OK) disable_output(&running);
    }
}

esp_err_t speaker_output_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(AUDIO_QUEUE_DEPTH, sizeof(packet_t));
    s.volume = CONFIG_APP_SPEAKER_VOLUME; s.rate = 24000; s.frame_ms = 60;
    s_pcm = heap_caps_malloc(PCM_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_pcm) s_pcm = malloc(PCM_SAMPLES * sizeof(int16_t));
    s_stereo = malloc(WRITE_FRAMES * 2 * sizeof(int16_t));
    esp_err_t err = ESP_ERR_NO_MEM;
    if (!s_lock || !s_queue || !s_pcm || !s_stereo) goto failed;
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    channel.dma_desc_num = 8; channel.dma_frame_num = WRITE_FRAMES;
    channel.auto_clear = true;
    err = i2s_new_channel(&channel, &s_tx, NULL);
    if (err != ESP_OK) goto failed;
    i2s_std_config_t config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SPEAKER_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = I2S_GPIO_UNUSED, .bclk = GPIO_NUM_15, .ws = GPIO_NUM_16,
                     .dout = GPIO_NUM_7, .din = I2S_GPIO_UNUSED},
    };
    err = i2s_channel_init_std_mode(s_tx, &config);
    if (err != ESP_OK) goto failed;
    s.initialized = true;
    if (xTaskCreate(playback_task, "max98357a", 12288, NULL, 5, NULL) != pdPASS) {
        err = ESP_ERR_NO_MEM; goto failed;
    }
    ESP_LOGI(TAG, "MAX98357A ready: DIN=7 BCLK=15 WS=16, 48kHz stereo, initial volume=%u%%", s.volume);
    return ESP_OK;
failed:
    s.initialized = false; s.last_error = err;
    if (s_tx) { i2s_del_channel(s_tx); s_tx = NULL; }
    if (s_queue) { vQueueDelete(s_queue); s_queue = NULL; }
    free(s_pcm); free(s_stereo); s_pcm = s_stereo = NULL;
    return err;
}

void speaker_output_cancel(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ++s.epoch; s.accepting = false; s.pending = 0;
    xSemaphoreGive(s_lock);
}

void speaker_output_power(bool present)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s.powered != present) {
        s.powered = present;
        if (!present) { ++s.epoch; s.accepting = false; s.pending = 0; }
    }
    xSemaphoreGive(s_lock);
}

esp_err_t speaker_output_begin(unsigned rate, unsigned frame_ms)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    if (!speaker_rate_supported(rate) || frame_duration(frame_ms) == ESP_OPUS_DEC_FRAME_DURATION_INVALID)
        return ESP_ERR_NOT_SUPPORTED;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = s.initialized && s.powered ? ESP_OK : ESP_ERR_INVALID_STATE;
    if (err == ESP_OK) {
        ++s.epoch; s.rate = rate; s.frame_ms = frame_ms;
        s.accepting = true; s.pending = 0;
        s.received = s.decoded = s.dropped = 0; s.output_frames = 0; s.last_error = ESP_OK;
    } else s.last_error = err;
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t speaker_output_push(const uint8_t *opus, size_t size)
{
    if (!s_lock || !opus || !size || size > 8192) return ESP_ERR_INVALID_ARG;
    uint8_t *copy = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!copy) copy = malloc(size);
    if (!copy) { error(ESP_ERR_NO_MEM); return ESP_ERR_NO_MEM; }
    memcpy(copy, opus, size);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    unsigned epoch = s.epoch;
    if (s.initialized && s.powered && s.accepting) {
        /* Reserve before enqueue, so the consumer cannot finish an uncounted
         * packet. Never wait on a full queue while holding the state mutex. */
        ++s.pending; ++s.received; err = ESP_OK;
    }
    xSemaphoreGive(s_lock);
    if (err == ESP_OK) {
        packet_t packet = {.epoch = epoch, .data = copy, .size = size};
        if (xQueueSend(s_queue, &packet, pdMS_TO_TICKS(250)) != pdTRUE) {
            err = ESP_ERR_NO_MEM;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (epoch == s.epoch) {
                if (s.pending) --s.pending;
                if (s.received) --s.received;
                ++s.dropped; s.last_error = err;
            }
            xSemaphoreGive(s_lock);
        }
    }
    if (err != ESP_OK) free(copy);
    return err;
}

void speaker_output_end(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY); s.accepting = false; xSemaphoreGive(s_lock);
}

bool speaker_output_busy(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY); bool busy = busy_locked(); xSemaphoreGive(s_lock);
    return busy;
}

bool speaker_output_playing(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY); bool playing = s.playing; xSemaphoreGive(s_lock);
    return playing;
}

uint64_t speaker_output_progress(void)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint64_t frames = s.output_frames;
    xSemaphoreGive(s_lock);
    return frames;
}

bool speaker_output_succeeded(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool succeeded = s.decoded && s.decoded == s.received && !s.dropped && s.last_error == ESP_OK;
    xSemaphoreGive(s_lock);
    return succeeded;
}

esp_err_t speaker_output_set_volume(unsigned volume)
{
    if (!s_lock || volume > 100) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_lock, portMAX_DELAY); s.volume = volume; xSemaphoreGive(s_lock);
    return ESP_OK;
}

void speaker_output_adjust_volume(int delta)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int volume = (int)s.volume + delta;
    s.volume = volume < 0 ? 0 : volume > 100 ? 100 : volume;
    xSemaphoreGive(s_lock);
}

void speaker_output_toggle_mute(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY); s.muted = !s.muted; xSemaphoreGive(s_lock);
}

esp_err_t speaker_output_test(void)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (s.initialized && s.powered && !busy_locked()) {
        packet_t packet = {.epoch = s.epoch + 1, .tone = true};
        if (xQueueSend(s_queue, &packet, 0) == pdTRUE) {
            ++s.epoch; s.pending = 1; ++s.tests; s.last_error = ESP_OK; err = ESP_OK;
        } else err = ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_lock);
    return err;
}

void speaker_output_add_state(cJSON *root)
{
    cJSON *out = cJSON_AddObjectToObject(root, "speaker");
    if (!s_lock) { cJSON_AddBoolToObject(out, "initialized", false); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cJSON_AddBoolToObject(out, "initialized", s.initialized);
    cJSON_AddBoolToObject(out, "powered", s.powered);
    cJSON_AddBoolToObject(out, "busy", busy_locked());
    cJSON_AddBoolToObject(out, "playing", s.playing);
    cJSON_AddBoolToObject(out, "muted", s.muted);
    cJSON_AddNumberToObject(out, "volume", s.volume);
    cJSON_AddNumberToObject(out, "source_rate", s.rate);
    cJSON_AddNumberToObject(out, "frame_ms", s.frame_ms);
    cJSON_AddNumberToObject(out, "received_packets", s.received);
    cJSON_AddNumberToObject(out, "decoded_packets", s.decoded);
    cJSON_AddNumberToObject(out, "queued_packets", s.pending);
    cJSON_AddNumberToObject(out, "dropped_packets", s.dropped);
    cJSON_AddNumberToObject(out, "errors", s.errors);
    cJSON_AddNumberToObject(out, "test_count", s.tests);
    cJSON_AddNumberToObject(out, "stack_free", s.stack_free);
    cJSON_AddNumberToObject(out, "output_frames", (double)s.output_frames);
    cJSON_AddStringToObject(out, "last_error", esp_err_to_name(s.last_error));
    xSemaphoreGive(s_lock);
    cJSON_AddNumberToObject(out, "output_rate", SPEAKER_RATE);
    cJSON_AddNumberToObject(out, "din_gpio", 7);
    cJSON_AddNumberToObject(out, "bclk_gpio", 15);
    cJSON_AddNumberToObject(out, "ws_gpio", 16);
}
