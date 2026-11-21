import os, serial, sys, time
PORT = os.environ.get('ESP_PORT', 'COM4')
dur = float(sys.argv[1]) if len(sys.argv) > 1 else 20
s = serial.Serial(PORT, 115200, timeout=0.2)
s.dtr = False; s.rts = True; time.sleep(0.15); s.rts = False
end = time.time() + dur
buf = b''
while time.time() < end:
    buf += s.read(4096)
s.close()
sys.stdout.buffer.write(buf)
