#include "voice_input.h"
#include "mic_dsp.h"
#include "xiaozhi_chat.h"
#include "tft_demo.h"
#include "wake_voice.h"
#include "voice_gate.h"
#include "esp_timer.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "driver/i2s_std.h"
#include "esp_heap_caps.h"
#include "esp_opus_enc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static SemaphoreHandle_t s_lock;
static i2s_chan_handle_t s_rx;
static int32_t *s_raw;
static int16_t *s_chunk;
static mic_filter_t s_filter;
static struct {
    bool initialized, powered, running, recording, stop, cancel, muted;
    bool automatic, auto_priming, streaming, stream_done, stream_cancelled;
    int64_t auto_started;
    voice_gate_t gate;
    unsigned auto_recordings;
    int16_t *pcm;
    size_t samples, last_samples, stream_cursor;
    unsigned peak, rms, raw_left_peak, raw_right_peak, clipped, blocks, errors, recording_peak;
    esp_err_t last_error;
} s;

static void finish_recording(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    /* A disconnect can release the live buffer after capture_task has already
       decided to finish. Do not hand a released buffer to the fallback path. */
    if (!s.recording) { xSemaphoreGive(s_lock); return; }
    int16_t *pcm = s.pcm;
    size_t samples = s.samples;
    bool cancelled = s.cancel || (s.automatic && !s.gate.heard_speech);
    bool streaming = s.streaming;
    unsigned peak = s.recording_peak;
    if (!streaming) s.pcm = NULL;
    else {
        s.stream_done = true;
        s.stream_cancelled = cancelled || samples < VOICE_RATE / 3 || !peak;
    }
    s.recording = s.stop = s.cancel = s.automatic = s.auto_priming = false;
    s.last_samples = samples;
    xSemaphoreGive(s_lock);
    if (streaming) {
        xiaozhi_chat_stream_progress();
        return;
    }
    if (cancelled || samples < VOICE_RATE / 3 || !peak) {
        free(pcm);
        xiaozhi_chat_cancel_voice(cancelled ? "录音已取消。" : !peak ? "麦克风数据为零，请检查供电、SCK/WS/SD 和 L/R 左声道接线。" : "录音太短，请按住对话键说完一句话后松开。");
    } else {
        /* Ownership changes only after a successful queue operation. */
        esp_err_t err = xiaozhi_chat_submit_voice(pcm, samples);
        if (err != ESP_OK) { free(pcm); xiaozhi_chat_cancel_voice("语音提交失败，请等待当前回答完成后重试。"); }
    }
}

static void capture_task(void *argument)
{
    (void)argument;
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool powered = s.powered, running = s.running;
        xSemaphoreGive(s_lock);
        if (!powered) {
            if (running) {
                i2s_channel_disable(s_rx);
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s.running = false; s.cancel = s.recording;
                bool recording = s.recording;
                xSemaphoreGive(s_lock);
                if (recording) finish_recording();
            }
            vTaskDelay(pdMS_TO_TICKS(50)); continue;
        }
        if (!running) {
            esp_err_t err = i2s_channel_enable(s_rx);
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s.running = err == ESP_OK; s.last_error = err;
            xSemaphoreGive(s_lock);
            if (err != ESP_OK) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
            memset(&s_filter, 0, sizeof(s_filter));
        }
        size_t bytes = 0;
        esp_err_t err = i2s_channel_read(s_rx, s_raw, 960 * 2 * sizeof(int32_t), &bytes, 200);
        if (err != ESP_OK || !bytes || bytes % 8) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            ++s.errors; s.last_error = err == ESP_OK ? ESP_ERR_INVALID_SIZE : err;
            s.cancel = s.recording;
            bool recording = s.recording;
            xSemaphoreGive(s_lock);
            if (recording) finish_recording();
            continue;
        }
        size_t count = bytes / 8;
        unsigned peak = 0, left = 0, right = 0, clips = 0;
        uint64_t squares = 0;
        for (size_t i = 0; i < count; ++i) {
            int32_t l = s_raw[2*i] >> 16, r = s_raw[2*i+1] >> 16;
            unsigned al = l < 0 ? -l : l, ar = r < 0 ? -r : r;
            if (al > left) left = al;
            if (ar > right) right = ar;
            bool clipped;
            int16_t value = mic_filter_sample(&s_filter, s_raw[2*i], 8, &clipped);
            s_chunk[i] = value;
            unsigned absolute = value < 0 ? -(int32_t)value : value;
            if (absolute > peak) peak = absolute;
            squares += (int32_t)value * (int32_t)value;
            if (clipped) ++clips;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s.peak = peak; s.rms = (unsigned)sqrt((double)squares / count);
        s.raw_left_peak = left; s.raw_right_peak = right;
        s.clipped = clips; ++s.blocks; s.last_error = ESP_OK;
        if (s.recording && !s.cancel && !s.automatic) {
            if (peak > s.recording_peak) s.recording_peak = peak;
            size_t remaining = VOICE_RATE * VOICE_MAX_SECONDS - s.samples;
            size_t take = count < remaining ? count : remaining;
            memcpy(s.pcm + s.samples, s_chunk, take * sizeof(int16_t));
            s.samples += take;
            if (s.samples >= VOICE_RATE * VOICE_MAX_SECONDS) s.stop = true;
        }
        if (s.recording && s.automatic && esp_timer_get_time()-s.auto_started >= 20000000) s.stop = true;
        bool finish = s.recording && (s.stop || s.cancel);
        bool stream_update = s.streaming;
        xSemaphoreGive(s_lock);
        wake_voice_feed(s_chunk, count, esp_timer_get_time());
        if (stream_update) xiaozhi_chat_stream_progress();
        if (finish) finish_recording();
    }
}

esp_err_t voice_input_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    s_raw = heap_caps_malloc(960 * 2 * sizeof(int32_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_chunk = malloc(960 * sizeof(int16_t));
    if (!s_raw || !s_chunk) { free(s_raw); free(s_chunk); return ESP_ERR_NO_MEM; }
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_desc_num = 6; channel.dma_frame_num = 240;
    esp_err_t err = i2s_new_channel(&channel, NULL, &s_rx);
    if (err == ESP_OK) {
        i2s_std_config_t config = {
            .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(VOICE_RATE),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg = {.mclk = I2S_GPIO_UNUSED, .bclk = GPIO_NUM_5, .ws = GPIO_NUM_4,
                         .dout = I2S_GPIO_UNUSED, .din = GPIO_NUM_6},
        };
        err = i2s_channel_init_std_mode(s_rx, &config);
    }
    if (err == ESP_OK && xTaskCreate(capture_task, "inmp441", 4096, NULL, 4, NULL) != pdPASS)
        err = ESP_ERR_NO_MEM;
    s.initialized = err == ESP_OK; s.last_error = err;
    if (err != ESP_OK) {
        if (s_rx) { i2s_del_channel(s_rx); s_rx = NULL; }
        free(s_raw); free(s_chunk); s_raw = NULL; s_chunk = NULL;
    }
    return err;
}

void voice_input_power(bool present)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY); s.powered = present; xSemaphoreGive(s_lock);
    if (!present) wake_voice_end_conversation();
}

static esp_err_t start_recording(bool automatic, bool followup)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s.initialized || !s.running || s.recording || s.streaming || s.pcm || s.muted) {
        xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE;
    }
    bool streaming = false;
    esp_err_t err = xiaozhi_chat_begin_voice(automatic, &streaming);
    if (err != ESP_OK) { xSemaphoreGive(s_lock); return err; }
    s.pcm = heap_caps_malloc(VOICE_RATE * VOICE_MAX_SECONDS * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s.pcm) {
        xSemaphoreGive(s_lock); xiaozhi_chat_cancel_voice("录音缓冲区分配失败。"); return ESP_ERR_NO_MEM;
    }
    s.samples = s.stream_cursor = 0;
    s.recording_peak = 0; s.stop = s.cancel = false;
    s.streaming = streaming; s.stream_done = s.stream_cancelled = false;
    s.automatic = automatic; s.auto_priming = automatic;
    memset(&s.gate, 0, sizeof(s.gate));
    /* Follow-up speech was confirmed by VAD already. Keep its first syllable
       eligible instead of discarding a fictitious wake-word tail. */
    if (followup) s.gate.ignore_until = 1;
    s.auto_started = esp_timer_get_time();
    if (automatic) ++s.auto_recordings;
    if (streaming && xiaozhi_chat_stream_start() != ESP_OK) {
        free(s.pcm); s.pcm = NULL; s.streaming = false;
        xSemaphoreGive(s_lock);
        xiaozhi_chat_cancel_voice("实时语音队列繁忙，请稍后再试。");
        return ESP_ERR_NO_MEM;
    }
    s.recording = true;
    xSemaphoreGive(s_lock);
    tft_demo_show_text("正在录音", streaming
        ? (automatic
            ? "正在听你说话。\n\n语音实时上传、云端自动断句。\n本地静音两秒兜底，最长20秒。\n回答后可直接接着说。"
            : "请对着麦克风说话。\n\n语音正在实时上传，松开对话键结束。\n每次最长 20 秒。")
        : "连接尚未就绪，先录音缓冲。\n松开后连接并发送给小智。");
    return ESP_OK;
}

esp_err_t voice_input_record(bool start)
{
    if (start) return start_recording(false, false);
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool recording = s.recording;
    if (recording) s.stop = true;
    xSemaphoreGive(s_lock);
    return recording ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static esp_err_t record_auto(bool followup)
{
    esp_err_t err = start_recording(true, followup);
    if (err == ESP_OK) {
        wake_voice_seed_recording(followup);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        /* Pre-roll preserves an interrupted syllable but must not consume the
           post-wake VAD guard, otherwise wake-word tail alone can be submitted. */
        if (!followup) s.gate.ignore_until = s.gate.total + 3200;
        s.gate.silence = 0;
        s.auto_priming = false;
        bool active = s.recording && !s.cancel;
        xSemaphoreGive(s_lock);
        if (active) wake_voice_auto_started(followup);
        else err = ESP_ERR_INVALID_STATE;
    }
    return err;
}

esp_err_t voice_input_record_auto(void) { return record_auto(false); }
esp_err_t voice_input_record_followup(void) { return record_auto(true); }

bool voice_input_auto_recording(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool automatic = s.recording && s.automatic;
    xSemaphoreGive(s_lock); return automatic;
}

static void auto_feed(const int16_t *pcm, size_t samples, bool speech, bool seed)
{
    if (!s_lock || !pcm || !samples) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s.recording || !s.automatic || s.cancel || s.stop || (s.auto_priming && !seed)) {
        xSemaphoreGive(s_lock); return;
    }
    size_t remaining = VOICE_RATE * VOICE_MAX_SECONDS - s.samples;
    size_t take = samples < remaining ? samples : remaining;
    memcpy(s.pcm + s.samples, pcm, take * sizeof(int16_t)); s.samples += take;
    for (size_t i = 0; i < take; ++i) {
        unsigned peak = pcm[i] < 0 ? -(int32_t)pcm[i] : pcm[i];
        if (peak > s.recording_peak) s.recording_peak = peak;
    }
    voice_gate_result_t result = voice_gate_step(&s.gate, take, speech);
    if (result != VOICE_GATE_CONTINUE) {
        s.stop = true; s.cancel = result == VOICE_GATE_CANCEL;
    }
    /* Capture task is the sole owner of finish_recording and buffer handoff. */
    bool streaming = s.streaming;
    xSemaphoreGive(s_lock);
    if (streaming) xiaozhi_chat_stream_progress();
}

void voice_input_auto_feed(const int16_t *pcm, size_t samples, bool speech)
{
    auto_feed(pcm, samples, speech, false);
}

void voice_input_auto_seed(const int16_t *pcm, size_t samples, bool speech)
{
    auto_feed(pcm, samples, speech, true);
}

size_t voice_input_stream_read(int16_t *frame, size_t capacity, bool *done, bool *cancelled)
{
    if (!s_lock || !frame || capacity != 960 || !done || !cancelled) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *done = false; *cancelled = !s.streaming || s.stream_cancelled;
    size_t available = s.samples - s.stream_cursor;
    size_t take = 0;
    if (!*cancelled && (available >= 960 || (s.stream_done && available))) {
        take = available < 960 ? available : 960;
        memcpy(frame, s.pcm + s.stream_cursor, take * sizeof(int16_t));
        if (take < 960) memset(frame + take, 0, (960 - take) * sizeof(int16_t));
        s.stream_cursor += take;
    }
    *done = s.stream_done && s.stream_cursor == s.samples;
    xSemaphoreGive(s_lock);
    return take;
}

void voice_input_stream_status(voice_stream_status_t *status)
{
    if (!status) return;
    *status = (voice_stream_status_t){0};
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    status->captured=s.samples; status->consumed=s.stream_cursor;
    status->recording=s.recording; status->done=s.stream_done;
    status->cancelled=!s.streaming || s.stream_cancelled;
    xSemaphoreGive(s_lock);
}

void voice_input_stream_release(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.recording = s.streaming = s.stream_done = s.stream_cancelled = false;
    s.stop = s.cancel = s.automatic = s.auto_priming = false;
    free(s.pcm); s.pcm = NULL;
    xSemaphoreGive(s_lock);
}

void voice_input_cancel(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s.recording) s.cancel = true;
    if (s.streaming) s.stream_cancelled = true; /* Also cancel a queued upload tail. */
    xSemaphoreGive(s_lock);
}
void voice_input_toggle_mute(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.muted = !s.muted;
    if (s.muted && s.recording) s.cancel = true;
    bool muted = s.muted;
    xSemaphoreGive(s_lock);
    if (muted) wake_voice_end_conversation();
}
bool voice_input_recording(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY); bool recording = s.recording; xSemaphoreGive(s_lock); return recording;
}
bool voice_input_muted(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY); bool muted = s.muted; xSemaphoreGive(s_lock); return muted;
}
void voice_input_add_state(cJSON *root)
{
    cJSON *mic = cJSON_AddObjectToObject(root, "microphone");
    if (!s_lock) { cJSON_AddBoolToObject(mic, "initialized", false); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cJSON_AddBoolToObject(mic, "initialized", s.initialized);
    cJSON_AddBoolToObject(mic, "powered", s.powered);
    cJSON_AddBoolToObject(mic, "running", s.running);
    cJSON_AddBoolToObject(mic, "recording", s.recording);
    cJSON_AddBoolToObject(mic, "automatic_recording", s.automatic);
    cJSON_AddBoolToObject(mic, "live_streaming", s.streaming);
    cJSON_AddBoolToObject(mic, "capture_complete", s.stream_done);
    cJSON_AddNumberToObject(mic, "stream_consumed_ms", s.stream_cursor * 1000 / VOICE_RATE);
    cJSON_AddNumberToObject(mic, "stream_pending_ms", s.streaming && s.samples>s.stream_cursor
        ? (s.samples-s.stream_cursor)*1000/VOICE_RATE : 0);
    cJSON_AddNumberToObject(mic, "auto_recordings", s.auto_recordings);
    cJSON_AddNumberToObject(mic, "silence_ms", s.gate.silence * 1000 / VOICE_RATE);
    cJSON_AddBoolToObject(mic, "muted", s.muted);
    cJSON_AddNumberToObject(mic, "recording_ms", s.samples * 1000 / VOICE_RATE);
    cJSON_AddNumberToObject(mic, "last_recording_ms", s.last_samples * 1000 / VOICE_RATE);
    cJSON_AddNumberToObject(mic, "peak", s.peak);
    cJSON_AddNumberToObject(mic, "rms", s.rms);
    cJSON_AddNumberToObject(mic, "raw_left_peak", s.raw_left_peak);
    cJSON_AddNumberToObject(mic, "raw_right_peak", s.raw_right_peak);
    cJSON_AddNumberToObject(mic, "clipped_samples", s.clipped);
    cJSON_AddNumberToObject(mic, "blocks", s.blocks);
    cJSON_AddNumberToObject(mic, "errors", s.errors);
    cJSON_AddStringToObject(mic, "last_error", esp_err_to_name(s.last_error));
    xSemaphoreGive(s_lock);
    cJSON_AddNumberToObject(mic, "gain", 8);
    cJSON_AddNumberToObject(mic, "sample_rate", VOICE_RATE);
    cJSON_AddNumberToObject(mic, "max_seconds", VOICE_MAX_SECONDS);
}

esp_err_t voice_input_send_pcm(const int16_t *samples, size_t count,
                             local_speech_packet_fn send, void *context, unsigned *frames)
{
    if (!samples || !count || count > VOICE_RATE * VOICE_MAX_SECONDS || !send || !frames) return ESP_ERR_INVALID_ARG;
    *frames = 0;
    void *encoder = NULL;
    esp_opus_enc_config_t config = ESP_OPUS_ENC_CONFIG_DEFAULT();
    config.sample_rate = VOICE_RATE; config.channel = 1; config.bitrate = 24000;
    config.frame_duration = ESP_OPUS_ENC_FRAME_DURATION_60_MS;
    config.complexity = 1; config.enable_vbr = true;
    if (esp_opus_enc_open(&config, sizeof(config), &encoder) != ESP_AUDIO_ERR_OK) return ESP_ERR_NO_MEM;
    int input_bytes = 0, output_bytes = 0;
    esp_err_t result = ESP_FAIL;
    uint8_t *pcm = NULL, *encoded = NULL;
    if (esp_opus_enc_get_frame_size(encoder, &input_bytes, &output_bytes) != ESP_AUDIO_ERR_OK || input_bytes != 1920) goto done;
    pcm = malloc(input_bytes); encoded = malloc(output_bytes);
    if (!pcm || !encoded) { result = ESP_ERR_NO_MEM; goto done; }
    TickType_t next = xTaskGetTickCount();
    for (size_t position = 0, tail = 0; position < count || tail < 5;) {
        memset(pcm, 0, input_bytes);
        size_t take = position < count ? count - position : 0;
        if (take > 960) take = 960;
        if (take) { memcpy(pcm, samples + position, take * sizeof(int16_t)); position += take; }
        else ++tail;
        esp_audio_enc_in_frame_t in = {.buffer = pcm, .len = input_bytes};
        esp_audio_enc_out_frame_t out = {.buffer = encoded, .len = output_bytes};
        if (esp_opus_enc_process(encoder, &in, &out) != ESP_AUDIO_ERR_OK ||
            send(encoded, out.encoded_bytes, context) != ESP_OK) goto done;
        ++*frames;
        vTaskDelayUntil(&next, pdMS_TO_TICKS(60));
    }
    result = ESP_OK;
done:
    free(pcm); free(encoded); esp_opus_enc_close(encoder);
    return result;
}
