import os, serial, time, urllib.request, json, sys
PORT = os.environ.get('ESP_PORT', 'COM4')
s = serial.Serial(PORT, 115200, timeout=0.2)
s.dtr = False; s.rts = True; time.sleep(0.15); s.rts = False
buf = b''
def pump(sec):
    global buf
    end = time.time() + sec
    while time.time() < end:
        buf += s.read(4096)
def post(body):
    req = urllib.request.Request('http://tracker.local/api/settings', data=json.dumps(body).encode(), headers={'Content-Type': 'application/json'})
    return urllib.request.urlopen(req, timeout=10).read().decode()
pump(18)
for r in (2, 1, 3, 0):
    try:
        post({'rotation': r})
    except Exception as e:
        print('POST failed', e)
    pump(2.5)
for l in buf.decode(errors='ignore').splitlines():
    if any(k in l for k in ('orient', 'power', 'E (', 'Guru', 'abort', 'co5300', 'power')):
        print(l[:170])
