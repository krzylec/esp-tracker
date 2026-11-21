import os, serial, time, sys
PORT = os.environ.get('ESP_PORT', 'COM4')
out = open('capture.log', 'wb')
s = serial.Serial(); s.port = PORT; s.baudrate = 115200; s.timeout = 0.5; s.dtr = False; s.rts = False; s.open()
end = time.time() + float(sys.argv[1])
while time.time() < end:
    d = s.read(4096)
    if d:
        out.write(d); out.flush()
