#include "wake_voice.h"
#include "voice_gate.h"
#include "wake_model_guard.h"
#include "wake_afe_guard.h"
#include "wake_listen_gate.h"
#include "wake_session.h"
#include "voice_input.h"
#include "speaker_output.h"
#include "xiaozhi_chat.h"
#include "tft_demo.h"
#include "chat_text.h"
#include "sdkconfig.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "esp_memory_utils.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "spi_flash_mmap.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_afe_config.h"
#include "model_path.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include <string.h>

#define FRAME_SAMPLES 960
#define POOL_COUNT 6
#define PRE_ROLL_SAMPLES 5120
#define FEED_STACK_BYTES (16*1024)
#define FETCH_STACK_BYTES (8*1024)
typedef struct { unsigned generation; size_t samples; int16_t data[FRAME_SAMPLES*2]; } feed_block_t;
static SemaphoreHandle_t s_lock, s_reference_lock;
static QueueHandle_t s_free, s_feed;
static feed_block_t *s_pool;
static echo_reference_t *s_reference;
static int16_t *s_pre_roll, *s_afe_input;
static size_t s_pre_head, s_pre_used;
static const esp_afe_sr_iface_t *s_afe;
static esp_afe_sr_data_t *s_data;
static srmodel_list_t *s_models;
static afe_config_t *s_config;
static int s_feed_size;
static wake_listen_gate_t s_listen_gate;
static wake_session_t s_session;
typedef enum { INIT_IDLE, INIT_QUEUED, INIT_STACK, INIT_HEADER, INIT_CRC, INIT_MODEL,
    INIT_CONFIG, INIT_AFE, INIT_FETCH, INIT_RUNNING, INIT_FAILED } init_stage_t;
typedef struct { uint32_t magic, stage, free_internal, largest_internal, internal_stack, check; } init_trace_t;
static RTC_NOINIT_ATTR volatile init_trace_t s_rtc_trace;
static init_trace_t s_previous_trace;
static esp_reset_reason_t s_boot_reason;
static struct {
    bool available, wanted, ready, initializing;
    unsigned generation, wakes, dropped, processed, errors;
    unsigned init_stage, init_free_internal, init_largest_internal;
    unsigned input_blocks, feed_calls, fetch_timeouts, fetch_errors;
    unsigned feed_accepted, feed_rejected;
    int last_feed_result, last_fetch_result, last_fetch_bytes;
    unsigned afe_fetch_samples, afe_ring_frames, vad_history_ms;
    unsigned detections, start_failures, input_peak, output_peak, followups;
    unsigned feed_stack_free, fetch_stack_free;
    bool vad_speech;
    bool listening, paused_for_reply;
    bool init_internal_stack;
    esp_err_t last_error;
    char phase[24], hint[192];
} s;

static const char *stage_name(unsigned stage)
{
    switch (stage) {
    case INIT_QUEUED:return "queued"; case INIT_STACK:return "stack_check";
    case INIT_HEADER:return "model_header"; case INIT_CRC:return "model_crc";
    case INIT_MODEL:return "model_mapping"; case INIT_CONFIG:return "afe_config";
    case INIT_AFE:return "afe_create"; case INIT_FETCH:return "fetch_task";
    case INIT_RUNNING:return "running"; case INIT_FAILED:return "failed";
    default:return "not_started";
    }
}

static const char *reset_name(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON:return "POWER_ON"; case ESP_RST_SW:return "SOFTWARE";
    case ESP_RST_PANIC:return "PANIC"; case ESP_RST_INT_WDT:return "INT_WDT";
    case ESP_RST_TASK_WDT:return "TASK_WDT"; case ESP_RST_WDT:return "WDT";
    case ESP_RST_BROWNOUT:return "BROWNOUT"; case ESP_RST_EXT:return "EXTERNAL";
    default:return "OTHER";
    }
}

static void checkpoint(init_stage_t stage, bool internal_stack)
{
    init_trace_t trace = {.magic=0x57414b32, .stage=stage,
        .free_internal=heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT),
        .largest_internal=heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT),
        .internal_stack=internal_stack};
    trace.check = trace.magic^trace.stage^trace.free_internal^trace.largest_internal^trace.internal_stack;
    s_rtc_trace.check = 0;
    s_rtc_trace.magic=trace.magic; s_rtc_trace.stage=trace.stage;
    s_rtc_trace.free_internal=trace.free_internal; s_rtc_trace.largest_internal=trace.largest_internal;
    s_rtc_trace.internal_stack=trace.internal_stack; s_rtc_trace.check=trace.check;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.init_stage=stage; s.init_free_internal=trace.free_internal;
    s.init_largest_internal=trace.largest_internal; s.init_internal_stack=internal_stack;
    xSemaphoreGive(s_lock);
}

static void set_status(const char *phase, const char *hint, esp_err_t err)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    chat_text_copy(s.phase, sizeof(s.phase), phase);
    chat_text_copy(s.hint, sizeof(s.hint), hint);
    s.last_error = err;
    if (err != ESP_OK) ++s.errors;
    xSemaphoreGive(s_lock);
}

bool wake_voice_enabled(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY); bool wanted = s.wanted; xSemaphoreGive(s_lock);
    return wanted;
}

unsigned wake_voice_auto_request_token(bool followup)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    unsigned token = followup ? s_session.epoch : s.generation;
    xSemaphoreGive(s_lock);
    return token;
}

bool wake_voice_auto_request_valid(bool followup, unsigned token)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool valid = s.wanted && s.ready && (followup
        ? wake_session_request_valid(&s_session, token, esp_timer_get_time())
        : token == s.generation);
    xSemaphoreGive(s_lock);
    return valid;
}

void wake_voice_auto_request_failed(bool followup, unsigned token)
{
    if (!s_lock || !followup) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (token == s_session.epoch) wake_session_request_failed(&s_session);
    xSemaphoreGive(s_lock);
}

void wake_voice_auto_started(bool followup)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s.wanted && s.ready) {
        wake_session_turn_started(&s_session);
        if (followup) ++s.followups;
    }
    xSemaphoreGive(s_lock);
}

void wake_voice_reply_finished(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    wake_session_reply_finished(&s_session);
    xSemaphoreGive(s_lock);
}

void wake_voice_end_conversation(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    wake_session_end(&s_session);
    s_pre_head = s_pre_used = 0;
    xSemaphoreGive(s_lock);
}

bool wake_voice_listening(void)
{
    if (!s_lock) return false;
    bool wifi,busy,answering;
    xiaozhi_chat_flags(&wifi,&busy,&answering);
    (void)wifi;(void)answering;
    bool recording=voice_input_recording(), playing=speaker_output_busy();
    int64_t now=esp_timer_get_time();
    xSemaphoreTake(s_lock,portMAX_DELAY);
    bool active=s.wanted&&s.ready, was_listening=s.listening;
    bool open=wake_listen_gate_open(&s_listen_gate,now,busy,playing,recording);
    s.listening=active&&open;
    s.paused_for_reply=active&&!open;
    if (!open) s_pre_head=s_pre_used=0;
    xSemaphoreGive(s_lock);
    if (active&&!open) set_status(busy||playing?"reply":"settling",
        busy||playing?"小智正在处理或播放回答，暂停监听，播完后自动恢复。":"播报已结束，稍候恢复唤醒监听。",ESP_OK);
    else if (active&&open&&!was_listening&&!recording)
        set_status("waiting","等待唤醒：你好，小智。",ESP_OK);
    return active&&open;
}

static void fetch_task(void *argument)
{
    (void)argument;
    unsigned generation = 0;
    bool pending = false;
    int64_t pending_at = 0;
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool enabled = s.wanted && s.ready;
        unsigned current = s.generation;
        xSemaphoreGive(s_lock);
        if (current != generation) { generation = current; pending = false; }
        /* Always drain the AFE while initialized, including just after disable. */
        afe_fetch_result_t *res = s_afe->fetch_with_delay(s_data, pdMS_TO_TICKS(100));
        unsigned stack_free=uxTaskGetStackHighWaterMark(NULL);
        xSemaphoreTake(s_lock,portMAX_DELAY);
        s.last_fetch_result=res?res->ret_value:ESP_FAIL;
        s.last_fetch_bytes=res?res->data_size:0;
        xSemaphoreGive(s_lock);
        if (!res || res->ret_value == ESP_FAIL || !res->data || res->data_size <= 0 || res->data_size % 2) {
            xSemaphoreTake(s_lock,portMAX_DELAY);
            s.fetch_stack_free=stack_free;
            if (!res || !res->data_size) ++s.fetch_timeouts; else ++s.fetch_errors;
            xSemaphoreGive(s_lock);
            continue;
        }
        if (!enabled || !wake_voice_enabled()) continue;
        if (voice_input_muted()) { wake_voice_end_conversation(); continue; }
        bool listening=wake_voice_listening();
        size_t samples = res->data_size / sizeof(int16_t);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s.generation != generation) { xSemaphoreGive(s_lock); continue; }
        ++s.processed;
        s.fetch_stack_free=stack_free;
        s.vad_speech=res->vad_state==VAD_SPEECH;
        s.output_peak=0;
        if (listening&&res->wakeup_state==WAKENET_DETECTED) ++s.detections;
        for (size_t i = 0; i < samples; ++i) {
            unsigned amplitude=res->data[i]<0?-(int32_t)res->data[i]:res->data[i];
            if (amplitude>s.output_peak) s.output_peak=amplitude;
            if (listening) {
                s_pre_roll[s_pre_head] = res->data[i]; s_pre_head = (s_pre_head+1)%PRE_ROLL_SAMPLES;
                if (s_pre_used < PRE_ROLL_SAMPLES) ++s_pre_used;
            }
        }
        xSemaphoreGive(s_lock);
        if (!listening) {
            pending=false;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            wake_session_step(&s_session, esp_timer_get_time(), false, false, 0);
            xSemaphoreGive(s_lock);
            continue;
        }
        if (voice_input_auto_recording()) {
            pending = false;
            voice_input_auto_feed(res->data, samples, res->vad_state == VAD_SPEECH);
            continue;
        }
        if (voice_input_recording()) continue; /* manual PTT wins */
        if (pending) {
            if (esp_timer_get_time()-pending_at > 3000000) {
                pending = false;
                wake_voice_end_conversation();
                set_status("waiting", "自动录音未启动，请再次唤醒：你好，小智。", ESP_ERR_TIMEOUT);
            }
            continue;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        wake_session_action_t action = wake_session_step(&s_session, esp_timer_get_time(),
            true, res->vad_state == VAD_SPEECH, samples);
        bool conversation = s_session.active;
        xSemaphoreGive(s_lock);
        if (action == WAKE_SESSION_EXPIRED) {
            set_status("waiting", "15 秒未继续说话，已回到等待唤醒：你好，小智。", ESP_OK);
            continue;
        }
        if (action == WAKE_SESSION_START) {
            esp_err_t err = xiaozhi_chat_continue_voice();
            if (err == ESP_OK) {
                pending = true; pending_at = esp_timer_get_time();
                set_status("listening", "已听到下一句，正在实时上传语音。", ESP_OK);
            } else {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                wake_session_request_failed(&s_session);
                ++s.start_failures;
                xSemaphoreGive(s_lock);
                set_status("followup", "暂时无法继续录音，请检查连接或使用 PTT1。", err);
            }
            continue;
        }
        if (conversation) {
            set_status("followup", "可以直接接着说，无需再叫唤醒词；15 秒不说话回到等待唤醒。", ESP_OK);
            continue;
        }
        bool wake = res->wakeup_state == WAKENET_DETECTED;
        if (wake) {
            esp_err_t err = xiaozhi_chat_wake_voice();
            if (err == ESP_OK) {
                pending = true; pending_at = esp_timer_get_time();
                xSemaphoreTake(s_lock, portMAX_DELAY);
                ++s.wakes;
                xSemaphoreGive(s_lock);
                set_status("listening", "已唤醒，语音实时上传；回答后可直接接着说。", ESP_OK);
            } else {
                xSemaphoreTake(s_lock,portMAX_DELAY);++s.start_failures;xSemaphoreGive(s_lock);
                set_status("waiting", "已识别唤醒词，但录音未开始：检查联网、绑定和麦克风开关。", err);
            }
        } else {
            bool wifi, busy, answering; xiaozhi_chat_flags(&wifi, &busy, &answering);
            (void)wifi; (void)answering;
            set_status(busy ? "reply" : "waiting", busy ? "等待小智回答；下一轮请再次叫唤醒词。" : "等待唤醒：你好，小智。", ESP_OK);
        }
    }
}

static esp_err_t initialize_afe(void)
{
    int stack_probe = 0;
    bool internal = esp_ptr_internal(&stack_probe);
    checkpoint(INIT_STACK, internal);
    if (!internal) return ESP_ERR_INVALID_STATE;
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "model");
    if (!part) return ESP_ERR_NOT_FOUND;
    checkpoint(INIT_HEADER, true);
    uint8_t buffer[1024];
    esp_err_t err = esp_partition_read(part, 0, buffer, WAKE_MODEL_HEADER_BYTES);
    if (err != ESP_OK) return err;
    if (!wake_model_header_valid(buffer, WAKE_MODEL_HEADER_BYTES, part->size)) return ESP_ERR_INVALID_RESPONSE;
    checkpoint(INIT_CRC, true);
    uint32_t crc = 0;
    for (size_t offset = 0; offset < WAKE_MODEL_IMAGE_BYTES;) {
        size_t bytes = WAKE_MODEL_IMAGE_BYTES-offset;
        if (bytes > sizeof(buffer)) bytes = sizeof(buffer);
        err = esp_partition_read(part, offset, buffer, bytes);
        if (err != ESP_OK) return err;
        crc = esp_rom_crc32_le(crc, buffer, bytes); offset += bytes;
        if (offset%16384 == 0) vTaskDelay(1);
    }
    if (crc != WAKE_MODEL_IMAGE_CRC32) return ESP_ERR_INVALID_CRC;
    /* The vendor constructor contains asserts. Reject low-memory activation
       before entering it instead of relying only on a NULL result. */
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT) < 48*1024 ||
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT) < 12*1024 ||
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT) < 1024*1024 ||
        spi_flash_mmap_get_free_pages(ESP_PARTITION_MMAP_DATA) < (part->size+65535)/65536) return ESP_ERR_NO_MEM;
    checkpoint(INIT_MODEL, true);
    s_models = esp_srmodel_init("model");
    if (!s_models || !esp_srmodel_filter(s_models, "wn", "nihaoxiaozhi")) return ESP_ERR_NOT_FOUND;
    checkpoint(INIT_CONFIG, true);
    afe_config_t *config = s_config = afe_config_init("MR", s_models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
    if (!config) return ESP_ERR_NO_MEM;
    config->aec_init = true; config->aec_mode = AEC_MODE_SR_LOW_COST;
    config->se_init = false; config->ns_init = true; config->afe_ns_mode = AFE_NS_MODE_WEBRTC;
    config->vad_init = true; config->vad_model_name = NULL; config->vad_mode = VAD_MODE_3;
    config->vad_min_speech_ms = 128; config->vad_min_noise_ms = 100;
    config->vad_delay_ms = 128;
    config->vad_mute_playback = false;
    config->wakenet_init = true; config->agc_init = false;
    config->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    config->afe_perferred_core = 1; config->afe_perferred_priority = 4;
    /* 128ms speech confirmation + 128ms VAD history needs 8 frames.
       The previous 8-frame ring left no room for the next input frame. */
    config->afe_ringbuf_size = 50;
    afe_config_check(config);
    s_afe = esp_afe_handle_from_config(config);
    checkpoint(INIT_AFE, true);
    s_data = s_afe ? s_afe->create_from_config(config) : NULL;
    /* Keep configuration/model strings alive for the AFE instance lifetime. */
    if (!s_data) return ESP_ERR_NO_MEM;
    s_feed_size = s_afe->get_feed_chunksize(s_data);
    if (s_feed_size <= 0 || s_feed_size > 4096 || s_afe->get_feed_channel_num(s_data) != 2) return ESP_ERR_NOT_SUPPORTED;
    int fetch_samples=s_afe->get_fetch_chunksize(s_data);
    if (fetch_samples<=0 || config->pcm_config.mic_num!=1 ||
        config->pcm_config.sample_rate!=16000 ||
        !wake_afe_buffer_fits(config->afe_ringbuf_size,fetch_samples,
            config->pcm_config.sample_rate,config->vad_min_speech_ms,config->vad_delay_ms)) return ESP_ERR_NOT_SUPPORTED;
    xSemaphoreTake(s_lock,portMAX_DELAY);
    s.afe_fetch_samples=fetch_samples;s.afe_ring_frames=config->afe_ringbuf_size;
    s.vad_history_ms=config->vad_min_speech_ms+config->vad_delay_ms;
    xSemaphoreGive(s_lock);
    s_afe_input = heap_caps_malloc(s_feed_size*2*sizeof(int16_t), MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if (!s_afe_input) return ESP_ERR_NO_MEM;
    /* Initialization success is insufficient if normal networking/codec tasks
       have no headroom left. Reserve 24 KiB after the fetch stack/TCB. */
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT) < 24*1024+FETCH_STACK_BYTES+1024 ||
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT) < FETCH_STACK_BYTES) return ESP_ERR_NO_MEM;
    checkpoint(INIT_FETCH, true);
    if (xTaskCreate(fetch_task, "wake_fetch", FETCH_STACK_BYTES, NULL, 3, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    return ESP_OK;
}

esp_err_t wake_voice_initialize_on_internal_task(void)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool needed = s.wanted && !s.ready && s.initializing;
    if (!needed) s.initializing = false;
    xSemaphoreGive(s_lock);
    if (!needed) return ESP_OK;
    set_status("initializing", "正在校验模型并加载回声消除，请稍候。", ESP_OK);
    esp_err_t err = initialize_afe();
    if (err != ESP_OK) {
        /* Runs on the same internal stack: munmap also manipulates cache. */
        if (s_data) { s_afe->destroy(s_data); s_data=NULL; }
        if (s_config) { afe_config_free(s_config); s_config=NULL; }
        if (s_models) { esp_srmodel_deinit(s_models); s_models=NULL; }
        free(s_afe_input); s_afe_input=NULL;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s.ready=err==ESP_OK; s.initializing=false;
    if (err!=ESP_OK) s.wanted=false;
    bool wanted=s.wanted;
    xSemaphoreGive(s_lock);
    if (err==ESP_OK) checkpoint(INIT_RUNNING, true);
    const char *hint = err==ESP_OK ? (wanted ? "等待唤醒：你好，小智。" : "按住说话模式。SW8 可切换语音唤醒。") :
        err==ESP_ERR_INVALID_RESPONSE || err==ESP_ERR_INVALID_CRC || err==ESP_ERR_NOT_FOUND
        ? "唤醒模型未完整烧录或校验失败，请执行完整工程 Flash。PTT1仍可使用。"
        : err==ESP_ERR_NO_MEM ? "唤醒初始化内存不足，请关闭摄像头、等待对话结束后重试。PTT1仍可使用。"
        : "唤醒初始化失败，请查看网页的阶段和错误。PTT1仍可使用。";
    set_status(err==ESP_OK ? (wanted ? "waiting" : "off") : "error", hint, err);
    if (wanted && err==ESP_OK) tft_demo_show_text("语音唤醒已就绪", "请说：你好，小智。\n\n回答后可直接接着说。\n云端自动判断句末，\n本地静音两秒兜底。\n每句最长 20 秒。\n15 秒不说话结束交流。\nSW8 返回按住说话。");
    else if (err!=ESP_OK) tft_demo_show_text("唤醒启动失败", hint);
    return err;
}

static void feed_task(void *argument)
{
    (void)argument;
    size_t used = 0; unsigned generation = 0;
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool wanted = s.wanted, ready = s.ready; unsigned current = s.generation;
        bool initializing = s.initializing;
        xSemaphoreGive(s_lock);
        if (wanted && !ready && !initializing) {
            bool wifi, busy, answering; xiaozhi_chat_flags(&wifi, &busy, &answering);
            (void)wifi; (void)answering;
            if (busy || speaker_output_busy()) {
                set_status("initializing", "等待当前对话结束后加载唤醒模型。", ESP_OK);
            } else {
                xSemaphoreTake(s_lock, portMAX_DELAY); s.initializing=true; xSemaphoreGive(s_lock);
                set_status("initializing", "正在安排内部RAM任务校验和加载模型。", ESP_OK);
                esp_err_t err=xiaozhi_chat_schedule_wake_init();
                if (err!=ESP_OK) {
                    xSemaphoreTake(s_lock, portMAX_DELAY); s.initializing=s.wanted=false; xSemaphoreGive(s_lock);
                    set_status("error", "模型加载任务未提交，请稍后再试。", err);
                }
            }
        }
        if (current != generation) {
            generation = current; used = 0;
            if (ready) s_afe->reset_buffer(s_data);
            xSemaphoreTake(s_lock, portMAX_DELAY); s_pre_head = s_pre_used = 0; xSemaphoreGive(s_lock);
        }
        unsigned slot;
        if (xQueueReceive(s_feed, &slot, pdMS_TO_TICKS(100)) != pdTRUE) continue;
        feed_block_t *block = s_pool+slot;
        if (wanted && ready && block->generation == generation) {
            unsigned peak=0;
            for (size_t i = 0; i < block->samples; ++i) {
                unsigned amplitude=block->data[2*i]<0?-(int32_t)block->data[2*i]:block->data[2*i];
                if (amplitude>peak) peak=amplitude;
                s_afe_input[2*used] = block->data[2*i];
                s_afe_input[2*used+1] = block->data[2*i+1];
                if (++used == (size_t)s_feed_size) {
                    int written=s_afe->feed(s_data, s_afe_input); used = 0;
                    unsigned stack_free=uxTaskGetStackHighWaterMark(NULL);
                    xSemaphoreTake(s_lock,portMAX_DELAY);
                    ++s.feed_calls;s.last_feed_result=written;
                    if (written>0) ++s.feed_accepted;else ++s.feed_rejected;
                    s.feed_stack_free=stack_free;xSemaphoreGive(s_lock);
                }
            }
            xSemaphoreTake(s_lock,portMAX_DELAY);++s.input_blocks;s.input_peak=peak;xSemaphoreGive(s_lock);
        }
        xQueueSend(s_free, &slot, 0);
    }
}

esp_err_t wake_voice_init(void)
{
    s_boot_reason = esp_reset_reason();
    init_trace_t previous = {.magic=s_rtc_trace.magic, .stage=s_rtc_trace.stage,
        .free_internal=s_rtc_trace.free_internal, .largest_internal=s_rtc_trace.largest_internal,
        .internal_stack=s_rtc_trace.internal_stack, .check=s_rtc_trace.check};
    if (previous.magic==0x57414b32 && previous.check==
        (previous.magic^previous.stage^previous.free_internal^previous.largest_internal^previous.internal_stack)) s_previous_trace=previous;
    s_lock = xSemaphoreCreateMutex(); s_reference_lock = xSemaphoreCreateMutex();
    s_free = xQueueCreate(POOL_COUNT, sizeof(unsigned)); s_feed = xQueueCreate(POOL_COUNT, sizeof(unsigned));
    s_pool = heap_caps_calloc(POOL_COUNT, sizeof(feed_block_t), MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    s_reference = heap_caps_calloc(1, sizeof(echo_reference_t), MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    s_pre_roll = heap_caps_malloc(PRE_ROLL_SAMPLES*sizeof(int16_t), MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if (!s_lock || !s_reference_lock || !s_free || !s_feed || !s_pool || !s_reference || !s_pre_roll) return ESP_ERR_NO_MEM;
    for (unsigned i = 0; i < POOL_COUNT; ++i) xQueueSend(s_free, &i, 0);
    set_status("off", "按住说话模式。SW8 可切换语音唤醒。", ESP_OK);
    /* AFE/DSP can call ROM code too: keep both inference task stacks internal. */
    bool started = xTaskCreate(feed_task, "wake_feed", FEED_STACK_BYTES, NULL, 3, NULL) == pdPASS;
    xSemaphoreTake(s_lock, portMAX_DELAY); s.available = started; xSemaphoreGive(s_lock);
    return started ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t wake_voice_set_enabled(bool enabled)
{
    if (!s_lock || !s_pool || !s_reference || !s_feed || !s_free) return ESP_ERR_INVALID_STATE;
    if (enabled && voice_input_muted()) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s.available) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE; }
    bool changed = s.wanted != enabled;
    if (changed) {
        s.wanted = enabled; ++s.generation;
        wake_session_end(&s_session);
        s_pre_head = s_pre_used = 0;
    }
    bool ready=s.ready;
    xSemaphoreGive(s_lock);
    if (changed) xiaozhi_chat_cancel_turn();
    if (!enabled && voice_input_auto_recording()) voice_input_cancel();
    set_status(enabled ? (ready?"waiting":"initializing") : "off", enabled ? (ready?"等待唤醒：你好，小智。":"正在加载唤醒模型，请等待就绪提示。") : "按住说话模式。SW8 可切换语音唤醒。", ESP_OK);
    tft_demo_show_text("语音模式", enabled ? (ready?"请说：你好，小智。\n\n回答后可直接接着说。\n云端自动判断句末，\n本地静音两秒兜底。\n每句最长 20 秒。\n15 秒不说话结束交流。\nSW8 返回按住说话。":"正在初始化唤醒。\n\n请等待“已就绪”提示。\n\n网页可查看模型状态\n及启动失败原因。") : "已切回按住说话。\n\n按住 PTT1，松开发送。\n\nSW8 开启语音唤醒。");
    return ESP_OK;
}

esp_err_t wake_voice_toggle(void) { return wake_voice_set_enabled(!wake_voice_enabled()); }

void wake_voice_feed(const int16_t *mono, size_t samples, int64_t block_end_us)
{
    if (!s_lock || !mono || !samples || samples > FRAME_SAMPLES) return;
    xSemaphoreTake(s_lock, portMAX_DELAY); bool active = s.wanted && s.ready; unsigned generation = s.generation; xSemaphoreGive(s_lock);
    if (!active) return;
    bool listening=wake_voice_listening();
    unsigned slot;
    if (xQueueReceive(s_free, &slot, 0) != pdTRUE) {
        xSemaphoreTake(s_lock, portMAX_DELAY); ++s.dropped; xSemaphoreGive(s_lock); return;
    }
    feed_block_t *block = s_pool+slot; block->generation = generation; block->samples = samples;
    int64_t first_tick = block_end_us*16000/1000000-(int64_t)samples;
    xSemaphoreTake(s_reference_lock, portMAX_DELAY);
    for (size_t i = 0; i < samples; ++i) {
        /* Keep AFE queues draining with silence; never feed reply audio back
           into WakeNet/VAD or seed a future recording from that audio. */
        block->data[2*i] = listening?mono[i]:0;
        block->data[2*i+1] = listening?echo_reference_sample(s_reference, first_tick+i):0;
    }
    xSemaphoreGive(s_reference_lock);
    if (xQueueSend(s_feed, &slot, 0) != pdTRUE) xQueueSend(s_free, &slot, 0);
}

void wake_voice_reference(const int16_t *stereo, size_t frames, int64_t written_at_us)
{
    if (!s_lock || !stereo || !s_reference) return;
    xSemaphoreTake(s_lock, portMAX_DELAY); bool active = s.wanted && s.ready; xSemaphoreGive(s_lock);
    if (!active) return;
    int64_t tick = (written_at_us+(int64_t)CONFIG_APP_WAKE_ECHO_DELAY_MS*1000)*16000/1000000;
    xSemaphoreTake(s_reference_lock, portMAX_DELAY);
    echo_reference_write(s_reference, stereo, frames, tick);
    xSemaphoreGive(s_reference_lock);
}

void wake_voice_seed_recording(bool followup)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t first = (s_pre_head+PRE_ROLL_SAMPLES-s_pre_used)%PRE_ROLL_SAMPLES;
    size_t take = PRE_ROLL_SAMPLES-first;
    if (take > s_pre_used) take = s_pre_used;
    if (take) voice_input_auto_seed(s_pre_roll+first, take, followup);
    if (s_pre_used > take) voice_input_auto_seed(s_pre_roll, s_pre_used-take, followup);
    xSemaphoreGive(s_lock);
}

void wake_voice_add_state(cJSON *root)
{
    cJSON *wake = cJSON_AddObjectToObject(root, "wake_voice");
    cJSON_AddStringToObject(wake, "phrase", "你好，小智");
    if (!s_lock) { cJSON_AddBoolToObject(wake, "initialized", false); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cJSON_AddBoolToObject(wake, "initialized", s.available);
    cJSON_AddBoolToObject(wake, "enabled", s.wanted);
    cJSON_AddBoolToObject(wake, "ready", s.ready);
    cJSON_AddBoolToObject(wake, "initializing", s.initializing);
    cJSON_AddStringToObject(wake, "phase", s.phase); cJSON_AddStringToObject(wake, "hint", s.hint);
    cJSON_AddStringToObject(wake, "last_error", esp_err_to_name(s.last_error));
    cJSON_AddNumberToObject(wake, "wake_count", s.wakes);
    cJSON_AddNumberToObject(wake, "interrupt_count", 0); /* Legacy telemetry. */
    cJSON_AddBoolToObject(wake,"interruption_enabled",false);
    cJSON_AddBoolToObject(wake,"continuous_enabled",true);
    cJSON_AddBoolToObject(wake,"conversation_active",s_session.active);
    cJSON_AddBoolToObject(wake,"waiting_for_followup",s_session.active && !s_session.awaiting_reply);
    cJSON_AddNumberToObject(wake,"followup_count",s.followups);
    cJSON_AddNumberToObject(wake,"conversation_idle_seconds",WAKE_SESSION_IDLE_US/1000000);
    int64_t remaining = s_session.idle_until_us - esp_timer_get_time();
    cJSON_AddNumberToObject(wake,"followup_remaining_ms",s_session.active && remaining>0 ? remaining/1000 : 0);
    cJSON_AddBoolToObject(wake,"listening",s.listening);
    cJSON_AddBoolToObject(wake,"paused_for_reply",s.paused_for_reply);
    cJSON_AddNumberToObject(wake,"resume_guard_ms",WAKE_REPLY_GUARD_US/1000);
    cJSON_AddNumberToObject(wake, "dropped_blocks", s.dropped); cJSON_AddNumberToObject(wake, "processed_blocks", s.processed);
    cJSON_AddNumberToObject(wake, "errors", s.errors);
    cJSON_AddNumberToObject(wake,"input_blocks",s.input_blocks);
    cJSON_AddNumberToObject(wake,"feed_calls",s.feed_calls);
    cJSON_AddNumberToObject(wake,"feed_accepted",s.feed_accepted);
    cJSON_AddNumberToObject(wake,"feed_rejected",s.feed_rejected);
    cJSON_AddNumberToObject(wake,"last_feed_result",s.last_feed_result);
    cJSON_AddNumberToObject(wake,"last_fetch_result",s.last_fetch_result);
    cJSON_AddNumberToObject(wake,"last_fetch_bytes",s.last_fetch_bytes);
    cJSON_AddNumberToObject(wake,"afe_fetch_samples",s.afe_fetch_samples);
    cJSON_AddNumberToObject(wake,"afe_ring_frames",s.afe_ring_frames);
    cJSON_AddNumberToObject(wake,"vad_history_ms",s.vad_history_ms);
    cJSON_AddNumberToObject(wake,"fetch_timeouts",s.fetch_timeouts);
    cJSON_AddNumberToObject(wake,"fetch_errors",s.fetch_errors);
    cJSON_AddNumberToObject(wake,"wake_detections",s.detections);
    cJSON_AddNumberToObject(wake,"wake_start_failures",s.start_failures);
    cJSON_AddNumberToObject(wake,"input_peak",s.input_peak);
    cJSON_AddNumberToObject(wake,"output_peak",s.output_peak);
    cJSON_AddBoolToObject(wake,"vad_speech",s.vad_speech);
    cJSON_AddNumberToObject(wake,"feed_stack_free",s.feed_stack_free);
    cJSON_AddNumberToObject(wake,"fetch_stack_free",s.fetch_stack_free);
    cJSON_AddNumberToObject(wake,"feed_stack_bytes",FEED_STACK_BYTES);
    cJSON_AddNumberToObject(wake,"fetch_stack_bytes",FETCH_STACK_BYTES);
    cJSON_AddStringToObject(wake, "init_stage", stage_name(s.init_stage));
    cJSON_AddBoolToObject(wake, "init_internal_stack", s.init_internal_stack);
    cJSON_AddNumberToObject(wake, "init_free_internal", s.init_free_internal);
    cJSON_AddNumberToObject(wake, "init_largest_internal", s.init_largest_internal);
    xSemaphoreGive(s_lock);
    cJSON_AddStringToObject(wake, "boot_reset_reason", reset_name(s_boot_reason));
    cJSON_AddNumberToObject(wake, "boot_reset_code", s_boot_reason);
    bool trace_valid=s_previous_trace.magic==0x57414b32;
    cJSON_AddBoolToObject(wake, "previous_init_trace", trace_valid);
    if (trace_valid) {
        cJSON_AddStringToObject(wake, "previous_init_stage", stage_name(s_previous_trace.stage));
        cJSON_AddNumberToObject(wake, "previous_init_free_internal", s_previous_trace.free_internal);
        cJSON_AddNumberToObject(wake, "previous_init_largest_internal", s_previous_trace.largest_internal);
        cJSON_AddBoolToObject(wake, "previous_init_internal_stack", s_previous_trace.internal_stack);
    }
    cJSON_AddBoolToObject(wake, "aec", true); cJSON_AddBoolToObject(wake, "vad", true);
    cJSON_AddNumberToObject(wake, "silence_ms", 2000); cJSON_AddNumberToObject(wake, "max_seconds", 20);
    cJSON_AddNumberToObject(wake, "echo_delay_ms", CONFIG_APP_WAKE_ECHO_DELAY_MS);
}
