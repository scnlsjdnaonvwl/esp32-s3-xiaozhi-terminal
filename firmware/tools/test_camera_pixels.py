"""Test production camera format selection, scaling and official JPEG decoder.

Uses synthetic images on this PC; this is not a real USB/camera/ESP32 test.
"""
from pathlib import Path
import ctypes as C
import io
import json
import os
import random
import struct
import subprocess
from PIL import Image

root = Path(__file__).resolve().parents[1]
out = root/'build/camera_view_review_20261010'
out.mkdir(parents=True, exist_ok=True)
stub = out/'host_stubs'
stub.mkdir(exist_ok=True)
(stub/'freertos').mkdir(exist_ok=True)
headers = {
    'sdkconfig.h': '#define CONFIG_JD_USE_ROM 0\n#define CONFIG_JD_SZBUF 512\n#define CONFIG_JD_FORMAT 0\n#define CONFIG_JD_USE_SCALE 1\n#define CONFIG_JD_TBLCLIP 1\n#define CONFIG_JD_FASTDECODE 1\n#define CONFIG_JD_DEFAULT_HUFFMAN 1\n',
    'esp_err.h': '#pragma once\n#include <stdint.h>\n#include <stddef.h>\ntypedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n#define ESP_ERR_NO_MEM 0x101\n#define ESP_ERR_INVALID_ARG 0x102\n',
    'esp_system.h': '#include <stdlib.h>\n#include <stdbool.h>\n#include <assert.h>\n#define MALLOC_CAP_DEFAULT 0\n#define heap_caps_malloc(size, caps) malloc(size)\n',
    'esp_rom_caps.h': '',
    'esp_log.h': '#define ESP_LOGE(tag, ...) ((void)(tag))\n',
    'esp_check.h': '#define ESP_GOTO_ON_FALSE(cond, code, label, tag, ...) do { (void)(tag); if (!(cond)) { ret=(code); goto label; } } while (0)\n#define ESP_RETURN_ON_FALSE(cond, code, tag, ...) do { (void)(tag); if (!(cond)) return (code); } while (0)\n',
    'freertos/FreeRTOS.h': '',
}
for name, content in headers.items():
    (stub/name).write_text(content, encoding='utf-8')
gcc = Path(r'D:\QT\qt\Tools\mingw810_64\bin\gcc.exe')
env = dict(os.environ)
env['PATH'] = str(gcc.parent) + os.pathsep + env['PATH']
jpeg = root/'components/esp_jpeg'
# Host-only ABI adaptation: Win64 size_t differs from the ESP32's 32-bit type.
# Firmware code is untouched by this host adaptation; the project's explicit
# JPEG input-boundary fix is included in both firmware and this test copy.
(stub/'tjpgd.h').write_text((jpeg/'tjpgd/tjpgd.h').read_text(encoding='utf-8').replace(
    '#if defined(_WIN32)', '#if 0 /* Host uses standard fixed-width integer types */'), encoding='utf-8')
for name in ('tjpgd.c','tjpgdcnf.h'):
    (stub/name).write_bytes((jpeg/'tjpgd'/name).read_bytes())
(stub/'jpeg_decoder_host.c').write_text((jpeg/'jpeg_decoder.c').read_text(encoding='utf-8').replace(
    'static unsigned int jpeg_decode_in_cb', 'static size_t jpeg_decode_in_cb').replace(
    'uint8_t *buff, unsigned int nbyte', 'uint8_t *buff, size_t nbyte'), encoding='utf-8')
dll = out/'camera_pixels_test.dll'
subprocess.run([str(gcc), '-std=c11', '-O2', '-Wall', '-Wextra', '-shared',
    '-I'+str(stub), '-I'+str(jpeg/'include'), '-I'+str(jpeg/'tjpgd'),
    str(root/'main/camera_pixels.c'), str(stub/'jpeg_decoder_host.c'),
    str(stub/'tjpgd.c'), str(jpeg/'jpeg_default_huffman_table.c'),
    '-o', str(dll)], check=True, env=env)
lib = C.CDLL(str(dll))
u8p = C.POINTER(C.c_uint8); u16p = C.POINTER(C.c_uint16)
lib.camera_select_interval.argtypes = [C.c_uint32,C.POINTER(C.c_uint32),C.c_size_t,C.c_uint32,C.c_uint32,C.c_uint32,C.c_uint]
lib.camera_select_interval.restype = C.c_uint32
lib.camera_mode_score.argtypes = [C.c_uint,C.c_uint,C.c_uint,C.c_uint32]
lib.camera_mode_score.restype = C.c_uint64
lib.camera_jpeg_dimensions.argtypes = [u8p,C.c_size_t,C.POINTER(C.c_uint),C.POINTER(C.c_uint)]
lib.camera_jpeg_dimensions.restype = C.c_bool
lib.camera_rgb565_fit.argtypes = [u16p,C.c_size_t,C.c_uint,C.c_uint,u16p,C.c_uint,C.c_uint]
lib.camera_rgb565_fit.restype = C.c_bool
lib.camera_yuy2_fit.argtypes = [u8p,C.c_size_t,C.c_uint,C.c_uint,u16p,C.c_uint,C.c_uint]
lib.camera_yuy2_fit.restype = C.c_bool
lib.camera_rgb565_view.argtypes = [u16p,C.c_size_t,C.c_uint,C.c_uint,u16p,C.c_uint,C.c_uint,C.c_uint,C.c_bool]
lib.camera_rgb565_view.restype = C.c_bool
lib.camera_yuy2_view.argtypes = [u8p,C.c_size_t,C.c_uint,C.c_uint,u16p,C.c_uint,C.c_uint,C.c_uint,C.c_bool]
lib.camera_yuy2_view.restype = C.c_bool
lib.camera_collect_intervals.argtypes = [C.c_uint,C.c_uint,C.c_uint,C.c_uint32,C.POINTER(C.c_uint32),C.c_size_t,
    C.c_uint32,C.c_uint32,C.c_uint32,C.c_uint,C.POINTER(C.c_uint32),C.c_size_t]
lib.camera_collect_intervals.restype = C.c_size_t
checks = []

def intervals(values, target):
    array = (C.c_uint32*len(values))(*values)
    return lib.camera_select_interval(333333,array,len(values),0,0,0,target)
assert intervals([333333,666666,2000000],5) == 2000000
assert intervals([333333,666666],5) == 666666
assert intervals([0,0],5) == 0
assert intervals([333333],0) == 0
assert lib.camera_select_interval(0,None,0,333333,2000000,333333,5) == 1999998
assert lib.camera_select_interval(0,None,0,333333,2000000,0,5) == 2000000
checks.append('UVC discrete/continuous frame intervals are selected from advertised values')
bad = 2**64-1
assert lib.camera_mode_score(1,320,240,333333) < lib.camera_mode_score(2,160,120,666666)
assert lib.camera_mode_score(2,320,240,2000000) != bad
assert lib.camera_mode_score(2,320,240,1000000) == bad
assert lib.camera_mode_score(1,1280,720,333333) == bad
assert lib.camera_mode_score(2,161,120,2000000) == bad
assert lib.camera_mode_score(3,160,120,2000000) == bad
checks.append('Prefer MJPEG and reject high-bandwidth/unsupported YUY2 profiles')
advertised=(C.c_uint32*6)(333333,666666,1000000,2000000,3333333,666666)
rates=(C.c_uint32*16)()
count=lib.camera_collect_intervals(2,160,120,3333333,advertised,6,0,0,0,15,rates,16)
assert list(rates[:count])==[666666,1000000,2000000,3333333]
checks.append('Advertised YUY2 15/10/5/3fps tried fastest first; duplicates and 30fps removed')
count=lib.camera_collect_intervals(2,320,240,3333333,advertised,6,0,0,0,15,rates,16)
assert list(rates[:count])==[2000000,3333333]
checks.append('Higher-resolution YUY2 falls back to bandwidth-safe 5/3fps')
count=lib.camera_collect_intervals(2,160,120,3333333,None,0,333333,3333333,333333,15,rates,16)
assert count>1 and rates[0]==666666 and list(rates[:count])==sorted(set(rates[:count]))
assert all((r-333333)%333333==0 for r in rates[:count])
count=lib.camera_collect_intervals(2,160,120,3333333,advertised,6,0,0,0,15,rates,1)
assert count==1 and rates[0]==666666
checks.append('Continuous intervals preserve advertised grid; output capacity respected')

def dimensions(data):
    buf = (C.c_uint8*len(data))(*data)
    w,h = C.c_uint(999),C.c_uint(999)
    valid = lib.camera_jpeg_dimensions(buf,len(data),C.byref(w),C.byref(h))
    if not valid: assert (w.value,h.value)==(999,999)
    return (w.value,h.value) if valid else None

image = Image.new('RGB',(320,240),'red')
encoded = io.BytesIO();image.save(encoded,format='JPEG',quality=90)
data = encoded.getvalue()
assert dimensions(data)==(320,240)
sof = data.index(b'\xff\xc0')
sof_end = sof + 2 + int.from_bytes(data[sof+2:sof+4],'big')
for size in range(sof_end): assert dimensions(data[:size]) is None
checks.append('Baseline JPEG dimensions and every truncated prefix before complete SOF')
progressive = io.BytesIO();image.save(progressive,format='JPEG',progressive=True)
assert dimensions(progressive.getvalue()) is None
oversize = bytearray(data);oversize[sof+7:sof+9]=struct.pack('!H',1280)
assert dimensions(bytes(oversize)) is None
checks.append('Reject progressive and oversized JPEG frames before allocating/decoding')
rng = random.Random(431)
for _ in range(1500):
    malformed = b'\xff\xd8'+bytes(rng.randrange(256) for _ in range(rng.randrange(60)))
    value = dimensions(malformed)
    assert value is None or (1<=value[0]<=640 and 1<=value[1]<=480)
checks.append('1500 malformed JPEG marker streams remain bounded and reject invalid dimensions')

src = (C.c_uint16*12)(*range(1,13))
dst = (C.c_uint16*(8*8+2))();dst[-2]=0x1234;dst[-1]=0x5678
assert lib.camera_rgb565_fit(src,12,4,3,dst,8,8)
assert list(dst[:8])==[0]*8 and list(dst[56:64])==[0]*8
assert list(dst[8:16])==[1,1,2,2,3,3,4,4]
assert dst[-2]==0x1234 and dst[-1]==0x5678
assert not lib.camera_rgb565_fit(src,11,4,3,dst,8,8)
checks.append('RGB565 aspect ratio, black bars, source bounds and destination guards')
for y,u,v,expected in [(16,128,128,0x0000),(235,128,128,0xffff),(81,90,240,0xf800)]:
    raw = (C.c_uint8*4)(y,u,y,v)
    target = (C.c_uint16*2)()
    assert lib.camera_yuy2_fit(raw,4,2,1,target,2,1)
    wire = bytes(target)
    pixels = [int.from_bytes(wire[i:i+2],'big') for i in (0,2)]
    assert pixels==[expected,expected], (y,u,v,pixels)
checks.append('YUY2 black/white/red conversion and TFT big-endian RGB565 wire order')
raw = (C.c_uint8*4)(16,128,235,128);target=(C.c_uint16*2)()
assert lib.camera_yuy2_fit(raw,4,2,1,target,2,1)
assert bytes(target)==b'\x00\x00\xff\xff'
assert not lib.camera_yuy2_fit(raw,3,2,1,target,2,1)
assert not lib.camera_yuy2_fit(raw,4,1,1,target,2,1)
checks.append('YUY2 alternating luma uses shared U/V; short/odd-width frames rejected')
for y,u,v,expected in [(145,54,34,0x07e0),(41,240,110,0x001f),(126,128,128,0x8410)]:
    raw=(C.c_uint8*4)(y,u,y,v);target=(C.c_uint16*2)()
    assert lib.camera_yuy2_fit(raw,4,2,1,target,2,1)
    assert int.from_bytes(bytes(target)[:2],'big')==expected
checks.append('YUY2 saturated green/blue and neutral gray retain BT.601 channel order')
src=(C.c_uint16*12)(*range(1,13))
for angle,expected,ow,oh in [(90,[9,5,1,10,6,2,11,7,3,12,8,4],3,4),
    (180,list(range(12,0,-1)),4,3),(270,[4,8,12,3,7,11,2,6,10,1,5,9],3,4)]:
    target=(C.c_uint16*14)();target[12]=0x1234;target[13]=0x5678
    assert lib.camera_rgb565_view(src,12,4,3,target,ow,oh,angle,True)
    assert list(target[:12])==expected and list(target[12:])==[0x1234,0x5678]
    checks.append(f'RGB565 {angle}-degree rotation maps every source cell and preserves guards')
gradient=(C.c_uint16*(160*120))(*range(1,160*120+1))
target=(C.c_uint16*(128*160+2))();target[-2]=0x1234;target[-1]=0x5678
assert lib.camera_rgb565_view(gradient,len(gradient),160,120,target,128,160,90,True)
assert target[0]==1+119*160+5 and target[128*160-1]==155
assert all(target[:128*160]) and list(target[-2:])==[0x1234,0x5678]
assert not lib.camera_rgb565_view(src,11,4,3,target,3,4,90,True)
assert not lib.camera_rgb565_view(src,12,4,3,target,3,4,45,True)
checks.append('160x120 image rotates and center-crops to fill 128x160 without bars, stretching or overflow')
rawbytes=bytes([81,90,81,240,41,240,41,110,145,54,145,34]*4)
raw=(C.c_uint8*len(rawbytes))(*rawbytes);normal=(C.c_uint16*24)();turned=(C.c_uint16*24)()
assert lib.camera_yuy2_fit(raw,len(raw),6,4,normal,6,4)
assert lib.camera_yuy2_view(raw,len(raw),6,4,turned,4,6,90,True)
expected=[normal[(3-x)*6+y] for y in range(6) for x in range(4)]
assert list(turned)==expected
assert not lib.camera_yuy2_view(raw,len(raw)-1,6,4,turned,4,6,90,True)
checks.append('YUY2 clockwise rotation preserves chroma pairs and exact RGB565 wire colors')

class Flags(C.Structure): _fields_=[('swap_color_bytes',C.c_uint8)]
class Advanced(C.Structure): _fields_=[('working_buffer',C.c_void_p),('working_buffer_size',C.c_size_t)]
class Private(C.Structure): _fields_=[('read',C.c_uint32)]
class Config(C.Structure):
    _fields_=[('indata',u8p),('indata_size',C.c_uint32),('outbuf',u8p),('outbuf_size',C.c_uint32),
              ('out_format',C.c_int),('out_scale',C.c_int),('flags',Flags),('advanced',Advanced),('priv',Private)]
class Output(C.Structure): _fields_=[('width',C.c_uint16),('height',C.c_uint16),('output_len',C.c_size_t)]
lib.esp_jpeg_decode.argtypes=[C.POINTER(Config),C.POINTER(Output)]
lib.esp_jpeg_decode.restype=C.c_int

def jpeg_decode(data,scale=0):
    encoded=(C.c_uint8*len(data))(*data)
    decoded=(C.c_uint8*(192*1024))()
    work=(C.c_uint8*8192)()
    config=Config(encoded,len(data),decoded,len(decoded),1,scale,Flags(1),Advanced(C.cast(work,C.c_void_p),len(work)),Private())
    output=Output()
    ret=lib.esp_jpeg_decode(C.byref(config),C.byref(output))
    assert ret==0,ret
    return bytes(decoded[:output.output_len]),output

for color,expected in [('red',0xf800),('green',0x0400),('blue',0x001f),('white',0xffff),('black',0)]:
    raw_image=Image.new('RGB',(32,32),color)
    encoded=io.BytesIO();raw_image.save(encoded,format='JPEG',quality=95)
    for scale in range(4):
        rgb,info=jpeg_decode(encoded.getvalue(),scale)
        assert (info.width,info.height)==(32//2**scale,32//2**scale)
        sample=int.from_bytes(rgb[:2],'big')
        actual_rgb=((sample>>11)*8,((sample>>5)&63)*4,(sample&31)*8)
        expected_rgb=((expected>>11)*8,((expected>>5)&63)*4,(expected&31)*8)
        # JPEG rounding may cross one RGB565 quantization step; color order must hold.
        assert all(abs(a-b)<=8 for a,b in zip(actual_rgb,expected_rgb)),(color,scale,actual_rgb,expected_rgb)
        checks.append(f'Official JPEG decoder {color}, scale 1/{2**scale}: RGB565 wire bytes and size')

def strip_dht(encoded):
    result=bytearray(encoded[:2]);pos=2
    while pos<len(encoded):
        assert encoded[pos]==255
        marker=encoded[pos+1]
        if marker==0xda:
            result.extend(encoded[pos:]);break
        length=int.from_bytes(encoded[pos+2:pos+4],'big')
        end=pos+2+length
        if marker!=0xc4:result.extend(encoded[pos:end])
        pos=end
    return bytes(result)
baseline,info=jpeg_decode(data,1)
no_tables=strip_dht(data)
decoded,no_info=jpeg_decode(no_tables,1)
assert decoded==baseline and (no_info.width,no_info.height)==(info.width,info.height)
checks.append('MJPEG without embedded Huffman tables decodes with the enabled default tables')

# Exercise the real decoder on truncated segments after a valid SOF/header.
# Its input callback must reject failed reads/skips instead of exceeding input.
for truncated in (data[:sof_end], data[:-100], b'\xff\xd8\xff\xe0\xff\xff\x00\x00'):
    encoded=(C.c_uint8*len(truncated))(*truncated)
    decoded=(C.c_uint8*(192*1024+2))();decoded[-2]=0xA5;decoded[-1]=0x5A
    work=(C.c_uint8*8192)()
    config=Config(encoded,len(truncated),decoded,len(decoded)-2,1,0,Flags(1),Advanced(C.cast(work,C.c_void_p),len(work)),Private())
    output=Output()
    result=lib.esp_jpeg_decode(C.byref(config),C.byref(output))
    assert result != 0
    assert config.priv.read <= len(truncated)
    assert (decoded[-2],decoded[-1])==(0xA5,0x5A)
checks.append('Official decoder input reads/skips stay bounded on truncated JPEG segments')

report={'passed':True,'checks':len(checks),'details':checks,
        'scope':'Production C + pinned official JPEG code on PC with synthetic images; no USB enumeration or real camera test'}
(out/'camera_pixels_test.json').write_text(json.dumps(report,ensure_ascii=False,indent=2),encoding='utf-8')
print(json.dumps({'passed':True,'checks':len(checks),'report':str(out/'camera_pixels_test.json')}))
