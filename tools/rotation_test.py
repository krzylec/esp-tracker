"""Cycles the display rotation over HTTP while logging the serial output.
Usage: python rotation_test.py [host] [serial_port]   (defaults: $TRACKER_HOST or tracker.local, $TRACKER_PORT or $ESP_PORT or COM4)"""
import json, os, sys, time, urllib.request

try:
    import serial
except ImportError:
    sys.exit("pyserial is required: pip install pyserial")

if any(a in ("-h", "--help") for a in sys.argv[1:]) or len(sys.argv) > 3:
    sys.exit(__doc__)
HOST = sys.argv[1] if len(sys.argv) > 1 else os.environ.get('TRACKER_HOST', 'tracker.local')
PORT = sys.argv[2] if len(sys.argv) > 2 else os.environ.get('TRACKER_PORT') or os.environ.get('ESP_PORT', 'COM4')


def post(body):
    req = urllib.request.Request('http://%s/api/settings' % HOST, data=json.dumps(body).encode(),
                                 headers={'Content-Type': 'application/json', 'X-Tracker': '1'})
    with urllib.request.urlopen(req, timeout=10) as resp:
        return resp.read().decode()


def main():
    try:
        s = serial.Serial(PORT, 115200, timeout=0.2)
    except serial.SerialException as e:
        sys.exit("cannot open %s: %s\n%s" % (PORT, e, __doc__))
    buf = b''
    try:
        s.dtr = False; s.rts = True; time.sleep(0.15); s.rts = False

        def pump(sec):
            nonlocal buf
            end = time.time() + sec
            while time.time() < end:
                buf += s.read(4096)
        pump(18)
        for r in (2, 1, 3, 0):
            try:
                post({'rotation': r})
            except Exception as e:
                print('POST failed', e)
            pump(2.5)
    finally:
        s.close()
    for l in buf.decode(errors='ignore').splitlines():
        if any(k in l for k in ('orient', 'power', 'E (', 'Guru', 'abort', 'co5300')):
            print(l[:170])


main()
