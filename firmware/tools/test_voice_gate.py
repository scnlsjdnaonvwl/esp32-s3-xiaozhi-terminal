"""Production silence/20-second policy, timestamped AEC reference and auto-buffer tests.

Host tests validate C logic, not acoustic wake/AEC performance or cloud replies.
"""
from pathlib import Path
import ctypes as C,json,os,random,subprocess
root=Path(__file__).resolve().parents[1];out=root/'build/wake_half_duplex_review_20261011';out.mkdir(exist_ok=True)
source=(root/'main/voice_input.c').read_text(encoding='utf-8')
def function(start,end):return source[source.index(start):source.index(end)]
wrapper=r'''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "voice_gate.h"
#define EXPORT __declspec(dllexport)
#define VOICE_RATE 16000
#define VOICE_MAX_SECONDS 20
#define portMAX_DELAY 0
static void *s_lock=(void*)1;
static void xSemaphoreTake(void *p,int t){(void)p;(void)t;}
static void xSemaphoreGive(void *p){(void)p;}
static struct {int16_t *pcm;size_t samples,last_samples;bool recording,automatic,stop,cancel;unsigned recording_peak;voice_gate_t gate;}s;
static int submitted,cancelled;
static int16_t *sent_pcm;static size_t sent_samples;
static void xiaozhi_chat_cancel_voice(const char *hint){(void)hint;++cancelled;}
static int xiaozhi_chat_submit_voice(int16_t *pcm,size_t samples){++submitted;sent_pcm=pcm;sent_samples=samples;return 0;}
#define ESP_OK 0
typedef int esp_err_t;
'''
wrapper+=function('static void finish_recording(void)','static void capture_task(')
wrapper+=function('void voice_input_auto_feed(','void voice_input_cancel(')
wrapper+=r'''
EXPORT void setup(void){free(s.pcm);free(sent_pcm);sent_pcm=NULL;memset(&s,0,sizeof(s));s.pcm=calloc(320000,sizeof(int16_t));s.recording=s.automatic=true;submitted=cancelled=0;sent_samples=0;}
EXPORT void feed(size_t n,bool speech){int16_t buffer[1024];if(n>1024)abort();for(size_t i=0;i<n;++i)buffer[i]=(int16_t)(1000+i);voice_input_auto_feed(buffer,n,speech);}
EXPORT size_t used(void){return s.samples;}
EXPORT int stopped(void){return s.stop;}
EXPORT int was_cancelled(void){return s.cancel;}
EXPORT void finalize(void){finish_recording();}
EXPORT int submissions(void){return submitted;}
EXPORT size_t sent(void){return sent_samples;}
EXPORT int cancellations(void){return cancelled;}
EXPORT int active(void){return s.recording;}
EXPORT void set_manual(void){s.automatic=false;}
EXPORT void cleanup(void){free(s.pcm);s.pcm=NULL;free(sent_pcm);sent_pcm=NULL;}
'''
(out/'voice_gate_host.c').write_text(wrapper,encoding='utf-8')
gcc=Path(r'D:\QT\qt\Tools\mingw810_64\bin\gcc.exe');env=dict(os.environ);env['PATH']=str(gcc.parent)+os.pathsep+env['PATH']
dll=out/'voice_gate_test.dll'
subprocess.run([str(gcc),'-std=c11','-O2','-Wall','-Wextra','-Werror','-shared','-Wl,--export-all-symbols','-I'+str(root/'main'),str(root/'main/voice_gate.c'),str(out/'voice_gate_host.c'),'-o',str(dll)],check=True,env=env)
lib=C.CDLL(str(dll))
class Gate(C.Structure):_fields_=[('total',C.c_size_t),('speech',C.c_size_t),('silence',C.c_size_t),('ignore_until',C.c_size_t),('heard_speech',C.c_bool)]
class Echo(C.Structure):_fields_=[('value',C.c_int16*8192),('tag',C.c_int64*8192)]
lib.voice_gate_step.argtypes=[C.POINTER(Gate),C.c_size_t,C.c_bool]
lib.echo_reference_write.argtypes=[C.POINTER(Echo),C.POINTER(C.c_int16),C.c_size_t,C.c_int64]
lib.echo_reference_sample.argtypes=[C.POINTER(Echo),C.c_int64];lib.echo_reference_sample.restype=C.c_int16
lib.feed.argtypes=[C.c_size_t,C.c_bool]
for name in ['used','sent']:getattr(lib,name).restype=C.c_size_t
checks=[]
g=Gate();assert lib.voice_gate_step(C.byref(g),3200,True)==0 and not g.heard_speech
assert lib.voice_gate_step(C.byref(g),2560,True)==0 and g.heard_speech
assert lib.voice_gate_step(C.byref(g),31999,False)==0
assert lib.voice_gate_step(C.byref(g),1,False)==1
checks.append('No automatic send before exactly 2 seconds of VAD silence after real speech')
g=Gate();lib.voice_gate_step(C.byref(g),6400,True)
for _ in range(5):
 assert lib.voice_gate_step(C.byref(g),16000,False)==0
 assert lib.voice_gate_step(C.byref(g),1600,True)==0
assert lib.voice_gate_step(C.byref(g),32000,False)==1
checks.append('Short pauses reset on new speech instead of ending the question')
g=Gate();assert lib.voice_gate_step(C.byref(g),79999,False)==0
assert lib.voice_gate_step(C.byref(g),1,False)==2
g=Gate();lib.voice_gate_step(C.byref(g),3200,True);lib.voice_gate_step(C.byref(g),2000,True)
assert lib.voice_gate_step(C.byref(g),74800,False)==2
checks.append('Wake-word tail or no question cancels without sending empty speech')
g=Gate();lib.voice_gate_step(C.byref(g),5120,False);g.ignore_until=g.total+3200
assert lib.voice_gate_step(C.byref(g),3200,True)==0 and not g.heard_speech
assert lib.voice_gate_step(C.byref(g),71680,False)==2
checks.append('Pre-roll does not consume the post-wake guard or make wake-word tail alone count as a question')
g=Gate();assert lib.voice_gate_step(C.byref(g),319999,True)==0
assert lib.voice_gate_step(C.byref(g),1,True)==1
checks.append('Continuous speech hits the exact 20-second sample limit')
rng=random.Random(20261011)
for _ in range(1000):
 g=Gate();lib.voice_gate_step(C.byref(g),6400,True)
 remaining=32000
 while remaining:
  n=min(remaining,rng.randint(1,960));remaining-=n
  assert lib.voice_gate_step(C.byref(g),n,False)==(1 if not remaining else 0)
checks.append('1000 varied block partitions preserve the silence endpoint')
echo=Echo();pcm=(C.c_int16*12)(100,999,200,999,300,999,-300,999,-600,999,-900,999)
lib.echo_reference_write(C.byref(echo),pcm,6,16000)
assert lib.echo_reference_sample(C.byref(echo),16000)==200
assert lib.echo_reference_sample(C.byref(echo),16001)==-600
for tick in [-1,15999,16002,16000+8192]:assert lib.echo_reference_sample(C.byref(echo),tick)==0
lib.echo_reference_write(C.byref(echo),pcm,6,16000+8192)
assert lib.echo_reference_sample(C.byref(echo),16000)==0
assert lib.echo_reference_sample(C.byref(echo),16000+8192)==200
checks.append('AEC uses actual scaled left PCM, 48k-to-16k averaging, timestamp alignment and zero for gaps/stale ring slots')
lib.setup()
for _ in range(10):lib.feed(512,False) # pre-roll
for _ in range(10):lib.feed(512,True)
for _ in range(62):lib.feed(512,False)
assert not lib.stopped()
lib.feed(256,False);assert lib.stopped() and not lib.was_cancelled()
used=lib.used();lib.feed(512,True);assert lib.used()==used
lib.finalize();assert lib.submissions()==1 and lib.sent()==used and not lib.active()
checks.append('Actual auto-feed/finish C hands one bounded PCM buffer to chat and ignores samples after stop')
lib.setup()
for _ in range(157):lib.feed(512,False)
assert lib.stopped() and lib.was_cancelled()
lib.finalize();assert not lib.submissions() and lib.cancellations()==1
lib.setup()
for _ in range(630):lib.feed(512,True)
assert lib.used()==320000 and lib.stopped()
lib.finalize();assert lib.sent()==320000 and lib.submissions()==1
lib.setup();lib.set_manual();lib.feed(512,True);assert lib.used()==0
lib.cleanup()
checks.append('Actual recording C rejects empty questions, caps PCM at 20 seconds and leaves manual capture untouched')
report={'passed':True,'checks':len(checks),'details':checks,'scope':'Production gate/reference/automatic-recording C on host; not a physical wake/AEC/cloud test'}
(out/'voice_gate_test.json').write_text(json.dumps(report,indent=2)+'\n',encoding='utf-8')
print(json.dumps({'passed':True,'checks':len(checks)}))
