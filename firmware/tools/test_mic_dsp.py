"""Exercise production microphone conversion and button debounce on the host."""
from pathlib import Path
import ctypes, json, math, os, subprocess

root = Path(__file__).resolve().parents[1]
out = root / 'build/mic_review_20261010'
out.mkdir(parents=True, exist_ok=True)
gcc = Path(r'D:\QT\qt\Tools\mingw810_64\bin\gcc.exe')
env = dict(os.environ)
env['PATH'] = str(gcc.parent) + os.pathsep + env['PATH']
dll = out / 'mic_dsp_test.dll'
subprocess.run([str(gcc), '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', '-shared',
                str(root/'main/mic_dsp.c'), '-o', str(dll)], check=True, env=env)
lib = ctypes.CDLL(str(dll))
class Filter(ctypes.Structure):
    _fields_ = [('previous_input', ctypes.c_int32), ('previous_output', ctypes.c_int32)]
class Key(ctypes.Structure):
    _fields_ = [('stable', ctypes.c_bool), ('candidate', ctypes.c_bool), ('count', ctypes.c_uint)]
lib.mic_filter_sample.argtypes = [ctypes.POINTER(Filter), ctypes.c_int32, ctypes.c_uint, ctypes.POINTER(ctypes.c_bool)]
lib.mic_filter_sample.restype = ctypes.c_int16
lib.key_debounce_update.argtypes = [ctypes.POINTER(Key), ctypes.c_bool, ctypes.c_uint]
lib.key_debounce_update.restype = ctypes.c_bool
checks = 0
# Golden I2S words establish signed alignment independently of filter history.
for word, gain, expected, saturated in [
    (0, 8, 0, False), (0x00010000, 8, 8, False), (-65536, 8, -8, False),
    (0x7FFFFF00, 1, 32767, False), (-2147483648, 1, -32768, False),
    (0x7FFFFF00, 8, 32767, True), (-2147483648, 8, -32768, True),
    (0x0000FF00, 8, 0, False), (-256, 8, -8, False),
]:
    filt = Filter(); clipped = ctypes.c_bool()
    assert lib.mic_filter_sample(ctypes.byref(filt), word, gain, ctypes.byref(clipped)) == expected
    assert clipped.value == saturated
    checks += 1
# A 1kHz acoustic tone must keep its frequency and gain after DC rejection.
for gain in [1, 4, 8, 16]:
    filt = Filter(); values = []
    for i in range(16000):
        raw = round(1000 * math.sin(2 * math.pi * 1000 * i / 16000))
        value = lib.mic_filter_sample(ctypes.byref(filt), raw * 65536, gain, None)
        if i >= 1000: values.append(value)
    rms = math.sqrt(sum(v*v for v in values)/len(values))
    assert abs(rms/(1000/math.sqrt(2)*gain) - 1) < .02
    checks += 1
filt = Filter()
for _ in range(5000):
    actual = lib.mic_filter_sample(ctypes.byref(filt), 1000 << 16, 8, None)
assert actual == 0, 'Constant DC must decay to zero'
checks += 1
for sequence, expected in [
    ([False]*5 + [True, False, True, False] + [True]*12 + [False,True,False,True] + [False]*12, [True,False]),
    ([True]*20 + [False]*20, [True,False]),
    ([False,True]*20, []),
    ([False]*20, []),
]:
    key = Key(); edges = []
    for pressed in sequence:
        if lib.key_debounce_update(ctypes.byref(key), pressed, 2): edges.append(bool(key.stable))
    assert edges == expected, (edges, expected)
    checks += 1
report = {'passed': True, 'checks': checks, 'tests': [
    'Signed 24-bit I2S alignment and 16-bit gain conversion',
    'Positive/negative saturation and clipping indicators',
    'DC removal', 'Bouncing keys, held keys and release edges without repeat events'
]}
(out/'mic_dsp_test.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
print(json.dumps(report, indent=2))
