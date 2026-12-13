"""Production conversation handlers with real cJSON, simulated time/transport/audio.

Exercises missing response/stop, stalled output, stale packets, cancellation and
hundreds of consecutive turns. No device, microphone acoustics or cloud calls.
"""
from pathlib import Path
import json
import os
import subprocess

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/dialog_recovery_review_20261015'
OUT.mkdir(parents=True, exist_ok=True)
source = (ROOT / 'main/xiaozhi_chat.c').read_text(encoding='utf-8')

def span(first, last):
    return source[source.index(first):source.index(last, source.index(first))]

globals_c = span('typedef struct {\n    bool wifi', 'static void dispose_voice_encoder(')
reset = span('static void stream_reset(void)', 'static void *external_alloc(')
failure = span('static void failure(', 'static esp_err_t identity_init(')
transport = span('static void close_ws(void)', 'static bool start_ws_transport(')
handler = span('static void answer_complete(void)', 'static void chat_task(')
api = span('esp_err_t xiaozhi_chat_action(', 'esp_err_t xiaozhi_chat_test_speaker(')
begin = span('esp_err_t xiaozhi_chat_begin_voice(', 'void xiaozhi_chat_stream_progress(')
listen = span('static bool listen_state(', 'static bool abort_speaking(')
validity = span('            if (job.type >= WS_UP', '            if (job.type == JOB_SEND || job.type == JOB_VOICE) {')
validity = validity.replace('continue;', 'return false;')

prefix = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>
#include "cJSON.h"
#include "dialog_guard.h"
#include "voice_upload_guard.h"
#define QUESTION_LIMIT 1024
#define REPLY_LIMIT 6144
#define ESP_OK 0
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_NO_MEM 0x101
#define portMAX_DELAY 0
#define pdTRUE 1
typedef int esp_err_t;
typedef void *esp_websocket_client_handle_t;
static void *s_lock=(void*)1, *s_queue=(void*)2;
static const char *TAG="test";
static void log_ignore(const char*t,const char*f,...){(void)t;(void)f;}
#define ESP_LOGI(...) log_ignore(__VA_ARGS__)
#define ESP_LOGW(...) log_ignore(__VA_ARGS__)
'''
stubs = r'''
static int64_t now=1000000;
static bool accepting, speaker_busy, sdk_stopped;
static unsigned begins, stops, destroys, wake_replies, wake_ends, pcm_releases, control_sends;
static uint64_t output_frames;
static int16_t *pcm;
static job_t queued;
static unsigned json_blocks;
static char last_listen_mode[16];
static void *json_alloc(size_t n){void*p=malloc(n);if(p)++json_blocks;return p;}
static void json_free(void*p){if(p){assert(json_blocks);--json_blocks;}free(p);}
static void xSemaphoreTake(void*p,int t){(void)p;(void)t;}
static void xSemaphoreGive(void*p){(void)p;}
static int64_t esp_timer_get_time(void){return now;}
static unsigned uxQueueMessagesWaiting(void*q){(void)q;return 192;}
static int xQueueSend(void*q,const job_t*j,int t){(void)q;(void)t;queued=*j;++control_sends;return pdTRUE;}
static int xQueueSendToFront(void*q,const job_t*j,int t){return xQueueSend(q,j,t);}
static void esp_opus_enc_close(void*p){(void)p;}
static void esp_websocket_client_clear_audio_queue(void*p){(void)p;}
static void voice_input_stream_release(void){free(pcm);pcm=NULL;++pcm_releases;}
static void voice_input_cancel(void){}
static bool voice_input_auto_recording(void){return false;}
static void wake_voice_end_conversation(void){++wake_ends;}
static void wake_voice_reply_finished(void){++wake_replies;}
static void speaker_output_cancel(void){accepting=speaker_busy=false;}
static bool speaker_output_busy(void){return accepting||speaker_busy;}
static bool speaker_output_succeeded(void){return true;}
static uint64_t speaker_output_progress(void){return output_frames;}
static int speaker_output_begin(unsigned r,unsigned d){(void)r;(void)d;++begins;accepting=true;return ESP_OK;}
static void speaker_output_end(void){accepting=false;}
static void device_mcp_reset_session(void){}
static cJSON *device_mcp_handle(cJSON*p){(void)p;return NULL;}
static cJSON *device_mcp_wrap_reply(cJSON*p,const char*s){(void)s;return p;}
static void device_mcp_note_reply(bool s){(void)s;}
static bool ws_send(cJSON*p){
    cJSON *type=cJSON_GetObjectItemCaseSensitive(p,"type");
    if(cJSON_IsString(type)&&!strcmp(type->valuestring,"listen")){
        cJSON *mode=cJSON_GetObjectItemCaseSensitive(p,"mode");
        snprintf(last_listen_mode,sizeof(last_listen_mode),"%s",cJSON_IsString(mode)?mode->valuestring:"");
    }
    cJSON_Delete(p);return true;
}
static void esp_websocket_client_request_stop(void*p){assert(p);++stops;}
static bool esp_websocket_client_is_stopped(void*p){assert(p);return sdk_stopped;}
static void esp_websocket_client_destroy(void*p){assert(p&&sdk_stopped);++destroys;}
static void tft_demo_show_text(const char*a,const char*b){(void)a;(void)b;}
static void chat_text_copy(char*d,size_t n,const char*s){snprintf(d,n,"%s",s);}
static bool chat_text_append(char*d,size_t n,const char*s,bool join){(void)join;size_t z=strlen(d);snprintf(d+z,n-z,"%s",s);return true;}
static const char*string_field(cJSON*r,const char*n){cJSON*i=cJSON_GetObjectItemCaseSensitive(r,n);return cJSON_IsString(i)?i->valuestring:"";}
static void phase(const char*p,const char*h){chat_text_copy(s_state.phase,sizeof(s_state.phase),p);chat_text_copy(s_state.hint,sizeof(s_state.hint),h);}
static void start_voice_stream(void){}
static void send_question(void){}
'''
cases = r'''
static bool job_valid(job_t job){
''' + validity + r'''
    return true;
}
static void setup(void){
    free(pcm);pcm=NULL;free(s_voice_encoded);s_voice_encoded=NULL;
    memset(&s_state,0,sizeof(s_state));memset(&s_dialog,0,sizeof(s_dialog));
    memset(&s_upload_guard,0,sizeof(s_upload_guard));s_voice_encoder=NULL;
    s_voice_stream_active=s_voice_stream_pending=s_tts_done=s_suppress_tts_until_stt=false;
    s_state.wifi=s_state.bound=s_state.connected=s_state.busy=true;
    s_state.voice=true;s_ws=(void*)3;s_retired_ws=NULL;s_hello=true;s_pending=false;
    sdk_stopped=accepting=speaker_busy=false;
    atomic_store(&s_interrupt_requested,false);atomic_store(&s_control,0);atomic_store(&s_cleanup,false);
    atomic_store(&s_mail_photo_started,false);
    now=1000000;dialog_guard_wait(&s_dialog,now);
}
int main(void){
    cJSON_Hooks hooks={json_alloc,json_free};cJSON_InitHooks(&hooks);
    setup();s_voice_stream_pending=true;s_state.voice_auto=true;
    assert(listen_state("start")&&!strcmp(last_listen_mode,"auto"));
    s_state.voice_auto=false;assert(listen_state("start")&&!strcmp(last_listen_mode,"manual"));
    s_state.voice_auto=true;s_voice_stream_pending=false;
    assert(listen_state("start")&&!strcmp(last_listen_mode,"manual"));
    assert(listen_state("stop")&&!*last_listen_mode&&!json_blocks);
    puts("Production listen/start uses auto only for live automatic input; PTT/text stay manual and stop has no mode.");

    setup();s_voice_stream_active=true;s_state.voice_auto=true;
    s_state.recording=s_state.voice_uploading=true;s_state.tx_pending=7;
    pcm=malloc(640000);dialog_guard_input(&s_dialog,now);
    handle_json("{\"type\":\"stt\",\"text\":\"\"}");
    assert(pcm&&s_voice_stream_active&&s_dialog.stage==DIALOG_INPUT);
    handle_json("{\"type\":\"stt\",\"text\":\"part\",\"final\":false}");
    handle_json("{\"type\":\"stt\",\"text\":\"part\",\"is_final\":false}");
    assert(pcm&&s_voice_stream_active&&s_dialog.stage==DIALOG_INPUT);
    handle_json("{\"type\":\"tts\",\"state\":\"stop\"}");
    assert(pcm&&s_voice_stream_active);
    handle_json("{\"type\":\"stt\",\"text\":\"question\"}");
    assert(!pcm&&!s_voice_stream_active&&!s_state.recording&&!s_state.voice_uploading&&!s_state.tx_pending);
    assert(s_state.busy&&s_dialog.stage==DIALOG_WAIT_REPLY&&s_state.server_endpoints==1);
    assert(!strcmp(s_state.endpoint_source,"server_stt"));
    unsigned n=begins;handle_json("{\"type\":\"tts\",\"state\":\"start\"}");
    assert(begins==n+1&&s_dialog.stage==DIALOG_REPLY&&s_state.server_endpoints==1);
    puts("Final cloud STT ends live capture before local silence; empty/provisional STT and stray TTS stop cannot end it.");

    setup();s_voice_stream_active=true;s_state.recording=s_state.voice_auto=true;
    pcm=malloc(640000);dialog_guard_input(&s_dialog,now);n=begins;
    handle_json("{\"type\":\"tts\",\"state\":\"start\"}");
    assert(!pcm&&!s_voice_stream_active&&!s_state.recording&&begins==n+1);
    assert(s_dialog.stage==DIALOG_REPLY&&!strcmp(s_state.endpoint_source,"server_tts"));
    puts("Auto TTS start without preceding STT stops capture and opens the speaker instead of discarding the reply.");

    setup();s_voice_stream_active=true;s_state.recording=true;
    pcm=malloc(640000);dialog_guard_input(&s_dialog,now);n=begins;
    handle_json("{\"type\":\"stt\",\"text\":\"early\"}");
    handle_json("{\"type\":\"tts\",\"state\":\"start\"}");
    assert(pcm&&s_state.recording&&s_voice_stream_active&&begins==n&&!s_state.server_endpoints);
    puts("PTT capture is never automatically cut by STT/TTS; existing manual behavior is preserved.");

    setup();s_voice_stream_active=true;s_state.recording=s_state.voice_auto=true;
    pcm=malloc(640000);dialog_guard_input(&s_dialog,now);
    atomic_store(&s_control,CONTROL_CANCEL);n=begins;
    handle_json("{\"type\":\"tts\",\"state\":\"start\"}");
    assert(pcm&&s_voice_stream_active&&begins==n&&!s_state.server_endpoints);
    service_control();assert(!pcm&&!s_state.busy);
    puts("Priority cancel wins over a simultaneous cloud auto endpoint and releases input exactly once.");

    for(int i=0;i<500;++i){
        setup();s_voice_stream_active=true;s_state.recording=s_state.voice_auto=true;
        pcm=malloc(640000);dialog_guard_input(&s_dialog,now);
        handle_json("{\"type\":\"stt\",\"text\":\"test\"}");
        handle_json("{\"type\":\"tts\",\"state\":\"start\"}");
        handle_json("{\"type\":\"tts\",\"state\":\"sentence_start\",\"text\":\"ok\"}");
        handle_json("{\"type\":\"tts\",\"state\":\"stop\"}");
        assert(!s_state.busy&&!s_state.recording&&!pcm&&s_dialog.stage==DIALOG_IDLE&&!json_blocks);
    }
    puts("500 automatic endpoint/reply lifecycles release PCM/JSON and return to continuous-conversation idle.");

    setup();unsigned before=s_state.recoveries;
    for(int i=0;i<30;++i){now+=1000000;
        handle_json("{\"type\":\"mcp\",\"payload\":{\"method\":\"ping\"}}");
        handle_json("{\"type\":\"stt\",\"text\":\"test\"}");check_dialog_health(now);}
    assert(!s_state.busy&&!s_state.recording&&s_state.reply_timeouts==1&&s_state.recoveries==before+1);
    assert(!s_ws&&s_retired_ws&&!s_hello&&!speaker_output_busy());
    unsigned freed=destroys;reap_ws();assert(destroys==freed);
    sdk_stopped=true;reap_ws();assert(destroys==freed+1&&!s_retired_ws);
    puts("Missing reply unlocks at 30s even with STT/MCP traffic; socket teardown never waits or destroys a live task.");

    setup();handle_json("{\"type\":\"tts\",\"state\":\"start\"}");
    handle_json("{\"type\":\"tts\",\"state\":\"sentence_start\",\"text\":\"hello\"}");
    assert(accepting&&s_state.busy);now+=14999999;check_dialog_health(now);assert(s_state.busy);
    ++now;check_dialog_health(now);assert(!s_state.busy&&!speaker_output_busy()&&s_state.reply_stalls==1);
    unsigned started=begins;handle_json("{\"type\":\"tts\",\"state\":\"start\"}");
    assert(!s_state.busy&&begins==started);
    puts("Lost TTS stop and stale idle TTS cannot permanently leave the speaker accepting or the recorder busy.");

    setup();handle_json("{\"type\":\"tts\",\"state\":\"start\"}");
    handle_json("{\"type\":\"tts\",\"state\":\"sentence_start\",\"text\":\"long answer\"}");
    for(int i=0;i<300;++i){now+=1000000;dialog_guard_progress(&s_dialog,now);check_dialog_health(now);assert(s_state.busy&&!s_state.recoveries);}
    started=begins;handle_json("{\"type\":\"tts\",\"state\":\"start\"}");assert(begins==started);
    speaker_busy=true;handle_json("{\"type\":\"tts\",\"state\":\"stop\"}");
    for(int i=0;i<15;++i){now+=1000000;output_frames+=48000;check_dialog_health(now);assert(s_state.busy);}
    now+=4000000;check_dialog_health(now);assert(!s_state.busy&&s_state.playback_stalls==1);
    puts("Five-minute progressing answers and progressing playback are allowed; frozen output is released at 4s.");

    setup();
    for(int i=0;i<500;++i){
        s_state.busy=true;s_state.answer[0]=0;now+=2000000;dialog_guard_wait(&s_dialog,now);
        handle_json("{\"type\":\"tts\",\"state\":\"start\"}");
        handle_json("{\"type\":\"tts\",\"state\":\"sentence_start\",\"text\":\"ok\"}");
        handle_json("{\"type\":\"tts\",\"state\":\"stop\"}");
        assert(!s_state.busy&&!s_tts_done&&!speaker_output_busy()&&s_dialog.stage==DIALOG_IDLE);
        assert(!json_blocks);
    }
    assert(wake_replies>=500);
    puts("500 production JSON reply lifecycles return to idle and reopen the wake conversation.");

    setup();s_voice_stream_active=true;s_voice_encoder=(void*)4;s_voice_encoded=malloc(128);pcm=malloc(640000);
    s_state.recording=true;s_upload_guard.requested=true;
    unsigned old_epoch=atomic_load(&s_input_epoch), sends=control_sends;
    xiaozhi_chat_cancel_turn();assert(atomic_load(&s_control)&&control_sends==sends);
    assert(service_control()==CONTROL_CANCEL);
    assert(!s_state.busy&&!s_state.recording&&!s_voice_stream_active&&!pcm&&s_voice_encoded&&s_voice_encoder);
    assert(!atomic_load(&s_control)&&atomic_load(&s_input_epoch)!=old_epoch);
    job_t stale={.type=JOB_STREAM_START,.generation=old_epoch};assert(!job_valid(stale));
    stale=(job_t){.type=WS_JSON,.generation=atomic_load(&s_generation)-1};assert(!job_valid(stale));
    puts("Priority cancellation releases recording, retains the reusable codec and rejects queued old starts/events.");

    setup();s_state.recording=false;phase("thinking", "waiting");bool streaming=false;
    assert(xiaozhi_chat_begin_voice(false,&streaming)==ESP_OK&&streaming&&atomic_load(&s_interrupt_requested));
    assert(xiaozhi_chat_stream_start()==ESP_OK&&queued.generation==atomic_load(&s_input_epoch));
    /* An old timer must not cancel a newly reserved manual interruption. */
    now+=120000000;check_dialog_health(now);assert(s_state.recording);
    setup();phase("thinking","waiting");assert(xiaozhi_chat_begin_voice(true,&streaming)==ESP_ERR_INVALID_STATE);
    assert(xiaozhi_chat_action("retry")==ESP_OK);assert(service_control()==CONTROL_RETRY&&!s_state.busy);
    puts("PTT can interrupt cloud wait; automatic capture cannot; reconnect control bypasses the normal FIFO.");

    dialog_guard_wait(&s_dialog,1000000);dialog_guard_tool_done(&s_dialog,30000000);
    assert(dialog_guard_check(&s_dialog,31000000,0)==DIALOG_OK);
    dialog_guard_tool_done(&s_dialog,100000000);
    assert(s_dialog.tool_allowance_us==45000000);
    assert(dialog_guard_check(&s_dialog,76000000,0)==DIALOG_WAIT_TIMEOUT);
    puts("Real camera/tool execution gets a bounded 45s allowance; repeated tools cannot extend waits forever.");

    setup();xiaozhi_chat_mail_photo_started();check_dialog_health(now);
    assert(s_dialog.tool_allowance_us==22000000&&s_state.wait_ms==0);
    now+=51000000;check_dialog_health(now);assert(s_state.busy);
    now+=1000000;check_dialog_health(now);assert(!s_state.busy&&s_state.reply_timeouts==1);
    puts("Accepted LAN photo extends cloud wait by 22s without unsigned wait-ms overflow.");

    setup();handle_json("{\"type\":\"tts\",\"state\":\"start\"}");now+=1000000;
    xiaozhi_chat_mail_photo_started();check_dialog_health(now);
    now+=1000000;handle_json("{\"type\":\"tts\",\"state\":\"sentence_start\",\"text\":\"photo preamble\"}");
    now=38000000;check_dialog_health(now);assert(s_state.busy);
    now=39000000;check_dialog_health(now);assert(!s_state.busy&&s_state.reply_stalls==1);
    puts("Spoken preamble and subsequent audio cannot erase the bounded photo-work allowance.");

    setup();for(int i=0;i<4;++i){xiaozhi_chat_mail_photo_started();check_dialog_health(now);}
    assert(s_dialog.tool_allowance_us==45000000&&s_state.wait_ms==0);
    now+=75000000;check_dialog_health(now);assert(!s_state.busy);
    setup();xiaozhi_chat_mail_photo_started();close_ws();assert(!atomic_load(&s_mail_photo_started));
    puts("Repeated photo work is capped at 45s; stale grants are cleared on session close.");
    assert(!json_blocks);
    return 0;
}
'''
test_c = OUT / 'dialog_recovery_host.c'
test_c.write_text(prefix + globals_c + stubs + listen + reset + failure + transport + handler + api + begin + cases, encoding='utf-8')
gcc = Path(r'D:\QT\qt\Tools\mingw810_64\bin\gcc.exe')
env = dict(os.environ)
env['PATH'] = str(gcc.parent) + os.pathsep + env['PATH']
exe = OUT / 'dialog_recovery_host.exe'
subprocess.run([str(gcc), '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                '-Wno-unused-function', '-Wno-unused-variable', '-Wno-missing-field-initializers', '-I'+str(ROOT/'main'),
                '-I'+str(ROOT/'components/cjson/include'), str(test_c),
                str(ROOT/'main/dialog_guard.c'), str(ROOT/'components/cjson/cJSON.c'), '-o', str(exe)],
               env=env, check=True)
subprocess.run([str(exe)], env=env, check=True)
report = {'passed': True, 'reply_rounds': 500, 'auto_endpoint_reply_rounds': 500, 'fault_scenarios': 19,
          'scope': 'Production JSON/cleanup/control/record-start handlers with real cJSON; simulated transport, clock, capture and speaker. No hardware/cloud test.'}
(OUT/'dialog_recovery_test.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
print(json.dumps(report))
