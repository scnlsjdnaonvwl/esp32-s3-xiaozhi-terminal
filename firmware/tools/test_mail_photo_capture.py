"""Production capture ownership, JPEG conversion and HTTP streaming on PC.
USB/scheduling/JPEG codec/HTTP sockets are stubs; no board, cloud or email.
"""
from pathlib import Path
import ctypes as C
import json
import os
import subprocess

root=Path(__file__).resolve().parents[1]
out=root/'build/mail_photo_review_20261017';out.mkdir(parents=True,exist_ok=True)
stub=out/'stubs';stub.mkdir(exist_ok=True)
(stub/'esp_err.h').write_text('''#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_TIMEOUT 0x107
static inline const char *esp_err_to_name(int e){return e==0?"ESP_OK":"ESP_ERROR";}
''',encoding='utf-8')
(stub/'esp_heap_caps.h').write_text('''#pragma once
#include <stddef.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
void *heap_caps_aligned_alloc(size_t,size_t,unsigned);
''',encoding='utf-8')
(stub/'esp_jpeg_enc.h').write_text('''#pragma once
#include <stdbool.h>
#include <stddef.h>
#define JPEG_ERR_OK 0
#define JPEG_ERR_NO_MEM 1
#define JPEG_PIXEL_FORMAT_YCbYCr 2
#define JPEG_SUBSAMPLE_422 3
#define JPEG_ROTATE_0D 0
#define DEFAULT_JPEG_ENC_CONFIG() {0}
typedef int jpeg_error_t;
typedef void *jpeg_enc_handle_t;
typedef struct {unsigned width,height;int src_type,subsampling,quality,rotate;bool task_enable;}jpeg_enc_config_t;
int jpeg_enc_open(const jpeg_enc_config_t*,jpeg_enc_handle_t*);
int jpeg_enc_process(jpeg_enc_handle_t,const unsigned char*,size_t,unsigned char*,size_t,int*);
void jpeg_enc_close(jpeg_enc_handle_t);
''',encoding='utf-8')

camera=(root/'main/camera_preview.c').read_text(encoding='utf-8')
bridge=(root/'main/mail_bridge.c').read_text(encoding='utf-8')
declaration=camera[camera.index('static uint32_t s_photo_serial;'):camera.index('/* Save the heap')]
finish=camera[camera.index('static void finish_photo('):camera.index('static bool photo_alive(')]
capture=camera[camera.index('static void expire_photo('):camera.index('static esp_err_t decode_frame(')]
http=bridge[bridge.index('static esp_err_t photo_reply('):bridge.index('static bool hex_id(')]
prefix=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "camera_preview.h"
#include "camera_pixels.h"
#include "esp_jpeg_enc.h"
#define EXPORT __declspec(dllexport)
#define portMAX_DELAY 0
#define pdMS_TO_TICKS(ms) (ms)
static void *s_lock=(void*)1;
static struct {bool initialized,powered,fault_latched,fatal;}s={true,true,false,false};
static unsigned blocks,mode;
static int64_t now=1000000;
static void *tracked_malloc(size_t n){void*p=malloc(n);if(p)++blocks;return p;}
static void tracked_free(void*p){if(p){assert(blocks);--blocks;free(p);}}
#define free tracked_free
static void xSemaphoreTake(void*p,int n){(void)p;(void)n;}
static void xSemaphoreGive(void*p){(void)p;}
static int64_t esp_timer_get_time(void){return now;}
static void vTaskDelay(unsigned ms);
static unsigned tool_time_grants;
static void xiaozhi_chat_mail_photo_started(void){++tool_time_grants;}
static void jpeg_fixture(unsigned char *p,size_t n,unsigned w,unsigned h){
    assert(n>=23);memset(p,0,n);p[0]=p[2]=255;p[1]=216;p[3]=192;p[5]=17;p[6]=8;
    p[7]=h>>8;p[8]=h;p[9]=w>>8;p[10]=w;p[11]=3;p[n-2]=255;p[n-1]=217;
}
void *heap_caps_aligned_alloc(size_t a,size_t n,unsigned flags){(void)a;(void)flags;return mode==6?NULL:tracked_malloc(n);}
static jpeg_enc_config_t codec_config;
int jpeg_enc_open(const jpeg_enc_config_t*c,jpeg_enc_handle_t*h){codec_config=*c;*h=NULL;if(mode==1)return JPEG_ERR_NO_MEM;*h=(void*)1;return 0;}
int jpeg_enc_process(jpeg_enc_handle_t h,const unsigned char*in,size_t n,unsigned char*out,size_t cap,int*bytes){
    (void)h;(void)in;(void)n;assert(cap>=32);
    assert(codec_config.quality==90&&codec_config.rotate==0&&!codec_config.task_enable);
    assert(codec_config.src_type==JPEG_PIXEL_FORMAT_YCbYCr&&codec_config.subsampling==JPEG_SUBSAMPLE_422);
    if(mode==2)return 2;
    jpeg_fixture(out,32,codec_config.width+(mode==3?8:0),codec_config.height);
    *bytes=mode==4?(int)cap+1:mode==5?0:32;return 0;
}
void jpeg_enc_close(jpeg_enc_handle_t h){(void)h;}
typedef struct {int unused;}httpd_req_t;
static char s_mac[18]="test-device",response_body[256],response_status[64];
static unsigned total_sent,chunks,max_chunk;
static bool send_failure;
static int httpd_resp_set_type(httpd_req_t*r,const char*s){(void)r;(void)s;return 0;}
static int httpd_resp_set_hdr(httpd_req_t*r,const char*a,const char*b){(void)r;(void)a;(void)b;return 0;}
static int httpd_resp_set_status(httpd_req_t*r,const char*s){(void)r;snprintf(response_status,sizeof(response_status),"%s",s);return 0;}
static int httpd_resp_sendstr(httpd_req_t*r,const char*s){(void)r;snprintf(response_body,sizeof(response_body),"%s",s);return 0;}
static int httpd_resp_send_chunk(httpd_req_t*r,const char*p,size_t n){
    (void)r;(void)p;if(send_failure)return ESP_FAIL;
    if(n){++chunks;total_sent+=n;if(n>max_chunk)max_chunk=n;}return 0;
}
'''
exports=r'''
static void vTaskDelay(unsigned ms){now+=ms*1000LL;camera_snapshot_t i={.data=tracked_malloc(32),.bytes=32,.width=640,.height=480,.format=1};jpeg_fixture(i.data,32,640,480);finish_photo(0,&i);}
EXPORT unsigned test_begin(unsigned timeout){uint32_t id=0;int e=camera_snapshot_begin(&id,timeout);return e?0:id;}
EXPORT int test_poll(unsigned id){camera_snapshot_t i={0};bool ready=false;int e=camera_snapshot_poll(id,&i,&ready);free(i.data);return e?e:ready?1:0;}
EXPORT int test_cancel(unsigned id){return camera_snapshot_cancel(id);}
EXPORT void test_finish(int error,unsigned bytes){camera_snapshot_t i={0};if(bytes){i=(camera_snapshot_t){.data=tracked_malloc(bytes),.bytes=bytes,.width=640,.height=480,.format=1};jpeg_fixture(i.data,bytes,640,480);}finish_photo(error,bytes?&i:NULL);}
EXPORT void test_expire(unsigned ms){now+=ms*1000LL;expire_photo();}
EXPORT unsigned test_blocks(void){return blocks;}
EXPORT int test_capture(void){camera_snapshot_t i={0};int e=camera_snapshot_capture(&i,1000);free(i.data);return e;}
EXPORT int test_http(const char *json){response_body[0]=0;response_status[0]=0;total_sent=chunks=max_chunk=0;cJSON*q=cJSON_Parse(json);httpd_req_t r={0};int e=handle_photo(&r,q);cJSON_Delete(q);return e;}
EXPORT const char *test_http_body(void){return response_body;}
EXPORT const char *test_http_status(void){return response_status;}
EXPORT unsigned test_sent(void){return total_sent;}
EXPORT unsigned test_chunks(void){return chunks;}
EXPORT unsigned test_max_chunk(void){return max_chunk;}
EXPORT unsigned test_grants(void){return tool_time_grants;}
EXPORT void test_send_failure(int on){send_failure=on;}
EXPORT int test_yuy2(unsigned fail){mode=fail;camera_snapshot_t i={.data=tracked_malloc(256),.bytes=256,.width=16,.height=8,.format=2};int e=camera_snapshot_encode_jpeg(&i);if(!e)assert(i.bytes==32&&i.format==1&&i.width==16&&i.height==8);free(i.data);mode=0;return e;}
'''
(out/'capture_host.c').write_text(prefix+declaration+finish+capture+
    (root/'main/camera_jpeg.c').read_text(encoding='utf-8')+http+exports,encoding='utf-8')
gcc=Path(r'D:\QT\qt\Tools\mingw810_64\bin\gcc.exe');env=dict(os.environ);env['PATH']=str(gcc.parent)+os.pathsep+env['PATH']
dll=out/'capture_host.dll'
subprocess.run([str(gcc),'-std=c11','-O2','-Wall','-Wextra','-Werror','-shared','-I'+str(stub),
    '-I'+str(root/'main'),'-I'+str(root/'components/cjson/include'),str(out/'capture_host.c'),
    str(root/'main/camera_pixels.c'),str(root/'components/cjson/cJSON.c'),'-o',str(dll)],check=True,env=env)
lib=C.CDLL(str(dll));lib.test_http.argtypes=[C.c_char_p]
lib.test_http_body.restype=lib.test_http_status.restype=C.c_char_p

id=lib.test_begin(1000);assert id
assert lib.test_begin(1000)==0 and lib.test_poll(id)==0
assert lib.test_poll(id+1)==0x103
lib.test_finish(0,32);assert lib.test_poll(id)==1 and lib.test_blocks()==0
assert lib.test_poll(id)==0x103
id=lib.test_begin(1000);assert lib.test_cancel(id)==0
lib.test_finish(0,32);assert lib.test_blocks()==0 # Late completed frame is discarded.
id=lib.test_begin(1000);lib.test_finish(0,32);assert lib.test_blocks()==1
assert lib.test_cancel(id)==0 and lib.test_blocks()==0
id=lib.test_begin(1000);lib.test_finish(0,32);lib.test_expire(9001)
assert lib.test_blocks()==0 and lib.test_poll(id)==0x103
id=lib.test_begin(1000);lib.test_expire(1001);assert lib.test_poll(id)==0x107
lib.test_finish(0,32);assert lib.test_blocks()==0
assert lib.test_capture()==0 and lib.test_blocks()==0
assert lib.test_yuy2(0)==0 and lib.test_blocks()==0
for mode in range(1,7):assert lib.test_yuy2(mode)!=0 and lib.test_blocks()==0

def http(action,**args):
    rc=lib.test_http(json.dumps({'action':action,**args}).encode())
    body=lib.test_http_body()
    return rc,json.loads(body) if body else None

_,reply=http('photo_start');id=reply['photo_id'];assert reply['ok']
_,reply=http('photo_fetch',photo_id=id);assert reply['ok'] and lib.test_http_status()==b'202 Accepted'
assert lib.test_grants()==1 # Fetch polls cannot repeatedly extend a conversation.
lib.test_finish(0,8193);rc,reply=http('photo_fetch',photo_id=id)
assert rc==0 and reply is None and lib.test_blocks()==0
assert lib.test_sent()==8193 and lib.test_chunks()==3 and lib.test_max_chunk()==4096
_,reply=http('photo_start');id=reply['photo_id'];lib.test_finish(0,8193)
lib.test_send_failure(1);rc,_=http('photo_fetch',photo_id=id);lib.test_send_failure(0)
assert rc==-1 and lib.test_blocks()==0
for invalid in [0,-1,1.5,2**32,'12']:
    _,reply=http('photo_fetch',photo_id=invalid);assert not reply['ok']

for i in range(500):
    id=lib.test_begin(1000);assert id
    lib.test_finish(0,32);assert lib.test_poll(id)==1 and lib.test_blocks()==0
report={'passed':True,'capture_cycles':500,'checks':['single owner/request IDs','pending HTTP 202','native JPEG pass-through',
    'YUY2 quality90/no rotation','encoder failure cleanup','cancel/timeout/uncollected TTL cleanup',
    '4096-byte streaming chunks','HTTP failure releases image','original synchronous vision capture wrapper'],
    'scope':'Production capture/JPEG/HTTP C with stub USB/codec/socket; no physical camera, cloud or SMTP.'}
(out/'capture_host_result.json').write_text(json.dumps(report,indent=2)+'\n',encoding='utf-8')
print(json.dumps(report))
