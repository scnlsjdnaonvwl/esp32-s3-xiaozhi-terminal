#include "local_speech.h"
#include <stdlib.h>
#include <string.h>
#include "esp_tts.h"
#include "esp_tts_voice_template.h"
#include "esp_opus_enc.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const void *s_voice_data;
static esp_partition_mmap_handle_t s_mapping;
/* Small RTC breadcrumbs survive a software panic; readable through the web. */
static RTC_NOINIT_ATTR volatile uint32_t s_trace_magic;
static RTC_NOINIT_ATTR volatile uint32_t s_trace_stage;
unsigned local_speech_last_stage(void) {return s_trace_magic==0x54545331?s_trace_stage:0;}
static void checkpoint(unsigned stage) {s_trace_magic=0x54545331;s_trace_stage=stage;}
static void *buffer_alloc(size_t size)
{
    void *p=heap_caps_malloc(size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    return p?p:malloc(size);
}
esp_err_t local_speech_send(const char *text,local_speech_packet_fn send,void *context,unsigned *frames)
{
    *frames=0;
    checkpoint(10);
    if (!s_voice_data) {
        const esp_partition_t *part=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,ESP_PARTITION_SUBTYPE_ANY,"voice_data");
        if (!part) return ESP_ERR_NOT_FOUND;
        esp_err_t err=esp_partition_mmap(part,0,part->size,ESP_PARTITION_MMAP_DATA,&s_voice_data,&s_mapping);
        if (err!=ESP_OK) return err;
        /* Espressif's data format starts with a voice header; erased Flash is invalid. */
        if (*(const uint32_t *)s_voice_data==UINT32_MAX) return ESP_ERR_INVALID_STATE;
    }
    checkpoint(20);
    esp_tts_voice_t *voice=esp_tts_voice_set_init(&esp_tts_voice_template,(void *)s_voice_data);
    if (!voice) return ESP_ERR_NO_MEM;
    checkpoint(30);
    esp_tts_handle_t tts=esp_tts_create(voice);
    void *encoder=NULL;
    esp_opus_enc_config_t config=ESP_OPUS_ENC_CONFIG_DEFAULT();
    config.sample_rate=16000;config.channel=1;config.bitrate=24000;
    config.frame_duration=ESP_OPUS_ENC_FRAME_DURATION_60_MS;
    config.complexity=1;config.enable_vbr=true;
    esp_err_t result=ESP_FAIL;
    uint8_t *pcm=NULL,*encoded=NULL;
    checkpoint(40);
    if (!tts || esp_opus_enc_open(&config,sizeof(config),&encoder)!=ESP_AUDIO_ERR_OK) {
        result=ESP_ERR_NO_MEM;goto done;
    }
    int input_size=0,output_size=0;
    checkpoint(50);
    if (esp_opus_enc_get_frame_size(encoder,&input_size,&output_size)!=ESP_AUDIO_ERR_OK || input_size!=1920)
        goto done;
    pcm=buffer_alloc(input_size);encoded=buffer_alloc(output_size);
    if (!pcm || !encoded) {result=ESP_ERR_NO_MEM;goto done;}
    checkpoint(60);
    if (!esp_tts_parse_chinese(tts,text)) {result=ESP_ERR_INVALID_ARG;goto done;}
    size_t filled=0;
    bool ended=false;
    int tail=5; /* 300ms silence closes the last syllable cleanly. */
    result=ESP_OK;
    TickType_t next_frame=xTaskGetTickCount();
    while (!ended || filled || tail>0) {
        if (!ended) {
            int samples=0;
            checkpoint(70);
            short *chunk=esp_tts_stream_play(tts,&samples,2);
            if (samples<=0) ended=true;
            size_t position=0,bytes=samples>0?(size_t)samples*2:0;
            while (position<bytes) {
                size_t take=input_size-filled;
                if (take>bytes-position) take=bytes-position;
                memcpy(pcm+filled,(uint8_t *)chunk+position,take);filled+=take;position+=take;
                if (filled==(size_t)input_size) {
                    esp_audio_enc_in_frame_t in={.buffer=pcm,.len=input_size};
                    esp_audio_enc_out_frame_t out={.buffer=encoded,.len=output_size};
                    checkpoint(80);
                    if (esp_opus_enc_process(encoder,&in,&out)!=ESP_AUDIO_ERR_OK) {result=ESP_FAIL;goto done;}
                    checkpoint(90);
                    if (send(encoded,out.encoded_bytes,context)!=ESP_OK) {result=ESP_FAIL;goto done;}
                    ++*frames;filled=0;
                    vTaskDelayUntil(&next_frame,pdMS_TO_TICKS(60));
                }
            }
        } else {
            memset(pcm+filled,0,input_size-filled);
            esp_audio_enc_in_frame_t in={.buffer=pcm,.len=input_size};
            esp_audio_enc_out_frame_t out={.buffer=encoded,.len=output_size};
            if (esp_opus_enc_process(encoder,&in,&out)!=ESP_AUDIO_ERR_OK ||
                send(encoded,out.encoded_bytes,context)!=ESP_OK) {result=ESP_FAIL;goto done;}
            ++*frames;
            if (!filled) --tail;
            filled=0;
            vTaskDelayUntil(&next_frame,pdMS_TO_TICKS(60));
        }
    }
done:
    checkpoint(100);
    free(pcm);free(encoded);
    if (encoder) esp_opus_enc_close(encoder);
    if (tts) esp_tts_destroy(tts);
    esp_tts_voice_set_free(voice);
    checkpoint(110);
    return result;
}
