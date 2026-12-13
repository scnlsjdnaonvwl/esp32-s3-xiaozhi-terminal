"""Run production queue, SDK write/drain and firmware packet enqueue with fakes.

Clock/socket/RTOS primitives are simulated. All queue and error handling logic
comes from the production C files; no hardware/cloud execution is claimed.
"""
from pathlib import Path
import json
import os
import subprocess
ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT/'build/audio_queue_review_20261016'
OUT.mkdir(parents=True, exist_ok=True)
sdk = (ROOT/'components/esp_websocket_client/esp_websocket_client.c').read_text(encoding='utf-8')
chat = (ROOT/'main/xiaozhi_chat.c').read_text(encoding='utf-8')
first = sdk.index('static int websocket_send_diagnosed(')
body = sdk[first:sdk.index('esp_websocket_client_handle_t esp_websocket_client_init(', first)]
send = chat[chat.index('static esp_err_t send_audio_packet('):chat.index('static bool listen_state(')]
prefix = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <errno.h>
#include "ws_audio_queue.h"
#define CONFIG_ESP_WS_CLIENT_SEPARATE_TX_LOCK 1
#define WS_TRANSPORT_OPCODES_FIN 128
#define WS_TRANSPORT_OPCODES_BINARY 2
#define WS_TRANSPORT_OPCODES_CONT 0
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_SIZE -2
#define ESP_ERR_INVALID_STATE -3
#define ESP_ERR_NO_MEM -4
#define STOPPED_BIT 1
#define WEBSOCKET_ERROR_TYPE_TCP_TRANSPORT 1
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define pdPASS 1
#define portMAX_DELAY 0xffffffffU
#define portTICK_PERIOD_MS 10
#define pdMS_TO_TICKS(ms) ((ms)/10)
typedef int esp_err_t;
typedef int ws_transport_opcodes_t;
typedef unsigned TickType_t;
typedef struct {int last_error,esp_tls_error_code,esp_tls_flags;} fake_tls_t;
typedef fake_tls_t* esp_tls_error_handle_t;
typedef struct {bool connected,run;void*transport,*tx_lock,*lock,*audio_lock;
unsigned *status_bits;ws_audio_queue_t*audio_tx;int buffer_size;uint8_t*tx_buffer;} client_t;
typedef client_t* esp_websocket_client_handle_t;
static client_t c;
static void *s_lock=(void*)1;
static esp_websocket_client_handle_t s_ws=&c;
static struct {unsigned audio_frames,last_send_ms,audio_stack_free;}s_state;
static bool s_voice_stream_active=true,s_voice_stream_pending;
static atomic_uint s_control;
static int s_protocol=1;
static const char *TAG="test";
static int64_t now;
static unsigned writes,aborts,send_delay_ms;
static bool lock_busy,write_failure,partial,clear_during_write,buffer_failure;
static uint8_t last[2048];static size_t last_size;
static fake_tls_t tls={0,-123,0};
static void log_fake(const char*t,const char*f,...){(void)t;(void)f;}
#define ESP_LOGE(...) log_fake(__VA_ARGS__)
#define ESP_LOGD(...) log_fake(__VA_ARGS__)
static int64_t esp_timer_get_time(void){return now;}
static unsigned uxTaskGetStackHighWaterMark(void*p){(void)p;return 10000;}
static void xSemaphoreTake(void*p,unsigned t){(void)p;(void)t;}
static void xSemaphoreGive(void*p){(void)p;}
static int xSemaphoreTakeRecursive(void*p,unsigned t){(void)p;if(lock_busy){now+=t*10000;return 0;}return pdPASS;}
static void xSemaphoreGiveRecursive(void*p){(void)p;}
static void *xSemaphoreCreateMutex(void){return (void*)1;}
static unsigned xEventGroupGetBits(unsigned*p){return *p;}
static void *heap_caps_calloc(size_t n,size_t s,int caps){(void)caps;return calloc(n,s);}
static bool esp_websocket_client_is_connected(client_t*p){return p&&p->connected;}
static int esp_websocket_new_buf(client_t*p,bool b){(void)p;(void)b;return buffer_failure?ESP_FAIL:ESP_OK;}
static void esp_websocket_free_buf(client_t*p,bool b){(void)p;(void)b;}
static void esp_websocket_client_error(client_t*p,const char*f,...){(void)p;(void)f;}
static void esp_websocket_client_abort_connection(client_t*p,int e){(void)e;++aborts;p->connected=false;}
static fake_tls_t *esp_transport_get_error_handle(void*p){(void)p;return &tls;}
static const char*esp_err_to_name(int e){(void)e;return "fake";}
static void esp_websocket_client_clear_audio_queue(client_t*p);
static int esp_transport_ws_send_raw(void*t,int op,const char*b,int len,int timeout){
    (void)t;(void)op;assert(timeout==5000);++writes;last_size=len;memcpy(last,b,len);
    now+=send_delay_ms*1000;
    if(clear_during_write){clear_during_write=false;esp_websocket_client_clear_audio_queue(&c);
        uint8_t next=99;assert(ws_audio_queue_push(c.audio_tx,&next,1));assert(!memcmp(last,b,len));}
    if(write_failure){errno=ETIMEDOUT;return -1;}
    return partial?len/2:len;
}
static int esp_websocket_client_send_bin(client_t*p,const char*b,int len,int timeout){
    (void)p;(void)b;(void)timeout;return len;}
'''
tests = r'''
static void reset(void){
    if(c.audio_tx)free(c.audio_tx);memset(&c,0,sizeof(c));
    static unsigned bits=STOPPED_BIT;c.status_bits=&bits;
    assert(esp_websocket_client_enable_audio_queue(&c)==ESP_OK);
    c.connected=c.run=true;c.transport=c.tx_lock=c.lock=(void*)2;
    c.tx_buffer=last;/* separate buffer below */
    static uint8_t tx_buffer[2048];c.tx_buffer=tx_buffer;c.buffer_size=sizeof(tx_buffer);
    now=1000;writes=aborts=0;lock_busy=write_failure=partial=clear_during_write=buffer_failure=false;
    send_delay_ms=0;s_protocol=1;s_state.audio_frames=0;s_voice_stream_active=true;
    atomic_store(&s_control,0);
}
int main(void){
    reset();uint8_t data[200];memset(data,7,sizeof(data));
    send_delay_ms=3000;int64_t before=now;
    assert(send_audio_packet(data,sizeof(data),NULL)==ESP_OK&&now==before&&writes==0&&s_state.audio_frames==0);
    drain_audio_queue(&c);ws_audio_stats_t stats={0};
    assert(esp_websocket_client_audio_stats(&c,&stats)&&stats.sent==1&&!stats.pending&&now-before==3000000);
    assert(stats.last.write_ms==3000&&stats.last.io_started&&stats.last.returned==200);
    puts("Enqueue never writes or waits for TCP; actual socket completion is counted independently.");

    reset();lock_busy=true;assert(send_audio_packet(data,200,NULL)==ESP_OK);
    for(int i=0;i<110;++i)drain_audio_queue(&c);
    esp_websocket_client_audio_stats(&c,&stats);
    assert(now>2000000&&writes==0&&!aborts&&stats.pending==1&&stats.lock_retries==110&&!stats.failed);
    lock_busy=false;drain_audio_queue(&c);esp_websocket_client_audio_stats(&c,&stats);
    assert(writes==1&&stats.sent==1&&!stats.pending);
    puts("A pre-write TX lock delay exceeding the old 2s limit safely retries the exact unsent frame.");

    reset();
    for(int i=0;i<100;++i){data[0]=i;assert(send_audio_packet(data,200,NULL)==ESP_OK);}
    esp_websocket_client_audio_stats(&c,&stats);assert(stats.pending==40&&stats.dropped==60);
    assert(ws_audio_queue_next(c.audio_tx)->data[0]==60);
    while(ws_audio_queue_stats(c.audio_tx).pending)drain_audio_queue(&c);
    assert(writes==40&&last[0]==99);
    puts("The 40-frame queue keeps recent audio and drops oldest without blocking the codec.");

    for(int kind=0;kind<2;++kind){
        reset();write_failure=!kind;partial=kind;send_audio_packet(data,200,NULL);send_audio_packet(data,200,NULL);
        drain_audio_queue(&c);esp_websocket_client_audio_stats(&c,&stats);
        assert(writes==1&&aborts==1&&stats.failed&&!stats.pending&&stats.sent==0);
        assert(stats.last.result==WS_TX_WRITE_FAILED&&stats.last.io_started);
        assert(stats.last.returned==(kind?100:-1));
        c.connected=true;drain_audio_queue(&c);assert(writes==1);
    }
    puts("Write failure and positive short write both stop the connection; uncertain frames are never retransmitted.");

    reset();buffer_failure=true;send_audio_packet(data,200,NULL);drain_audio_queue(&c);
    esp_websocket_client_audio_stats(&c,&stats);assert(stats.failed&&stats.last.result==WS_TX_NO_MEMORY&&!stats.last.io_started&&writes==0);
    reset();clear_during_write=true;send_audio_packet(data,200,NULL);drain_audio_queue(&c);
    esp_websocket_client_audio_stats(&c,&stats);assert(writes==2&&stats.sent==1&&!stats.pending&&last[0]==99);
    puts("Allocation failure is distinct; cancellation preserves in-flight bytes and fences old completion counters.");

    reset();for(int turn=0;turn<1000;++turn){
        esp_websocket_client_clear_audio_queue(&c);
        for(int i=0;i<20;++i){data[0]=i;send_audio_packet(data,200,NULL);}
        while(ws_audio_queue_stats(c.audio_tx).pending)drain_audio_queue(&c);
        esp_websocket_client_audio_stats(&c,&stats);assert(stats.sent==20&&!stats.pending&&!stats.failed);
    }
    assert(writes==20000);free(c.audio_tx);c.audio_tx=NULL;
    puts("1000 queue epochs and 20000 packets drain without residual queue state.");
}
'''
path=OUT/'audio_tx_pipeline.c'
path.write_text(prefix+body+send+tests,encoding='utf-8')
gcc=Path(r'D:\QT\qt\Tools\mingw810_64\bin\gcc.exe')
env=dict(os.environ);env['PATH']=str(gcc.parent)+os.pathsep+env['PATH']
exe=OUT/'audio_tx_pipeline.exe'
subprocess.run([str(gcc),'-std=c11','-O2','-Wall','-Wextra','-Werror','-Wno-unused-function',
               '-Wno-misleading-indentation','-I'+str(ROOT/'components/esp_websocket_client/include'),
               str(path),str(ROOT/'components/esp_websocket_client/ws_audio_queue.c'),'-o',str(exe)],env=env,check=True)
subprocess.run([str(exe)],env=env,check=True)
report={'passed':True,'queue_epochs':1000,'packets':20000,'capacity_frames':40,
        'scope':'Production SDK write/queue/drain plus firmware enqueue; simulated RTOS, clock and socket. No board/cloud validation.'}
(OUT/'pipeline_test.json').write_text(json.dumps(report,indent=2),encoding='utf-8')
print(json.dumps(report))
