"""Resets the board and dumps its serial output to stdout.
Usage: python serial_monitor.py [seconds] [serial_port]   (defaults: 20 s, $TRACKER_PORT or $ESP_PORT or COM4)"""
import os, sys, time

try:
    import serial
except ImportError:
    sys.exit("pyserial is required: pip install pyserial")

try:
    dur = float(sys.argv[1]) if len(sys.argv) > 1 else 20
except ValueError:
    sys.exit(__doc__)
PORT = sys.argv[2] if len(sys.argv) > 2 else os.environ.get('TRACKER_PORT') or os.environ.get('ESP_PORT', 'COM4')
try:
    s = serial.Serial(PORT, 115200, timeout=0.2)
except serial.SerialException as e:
    sys.exit("cannot open %s: %s\n%s" % (PORT, e, __doc__))
buf = b''
try:
    s.dtr = False; s.rts = True; time.sleep(0.15); s.rts = False
    end = time.time() + dur
    while time.time() < end:
        buf += s.read(4096)
finally:
    s.close()
sys.stdout.buffer.write(buf)
