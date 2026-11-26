"""Captures the board's serial output to a log file without resetting it.
Usage: python serial_capture.py <seconds> [serial_port] [out_file]
Defaults: port $TRACKER_PORT or $ESP_PORT or COM4, file capture.log"""
import os, sys, time

try:
    import serial
except ImportError:
    sys.exit("pyserial is required: pip install pyserial")

if len(sys.argv) < 2:
    sys.exit(__doc__)
try:
    dur = float(sys.argv[1])
except ValueError:
    sys.exit(__doc__)
PORT = sys.argv[2] if len(sys.argv) > 2 else os.environ.get('TRACKER_PORT') or os.environ.get('ESP_PORT', 'COM4')
OUT = sys.argv[3] if len(sys.argv) > 3 else 'capture.log'
s = serial.Serial()
s.port = PORT; s.baudrate = 115200; s.timeout = 0.5; s.dtr = False; s.rts = False
try:
    s.open()
except serial.SerialException as e:
    sys.exit("cannot open %s: %s\n%s" % (PORT, e, __doc__))
try:
    with open(OUT, 'wb') as out:
        end = time.time() + dur
        while time.time() < end:
            d = s.read(4096)
            if d:
                out.write(d); out.flush()
finally:
    s.close()
