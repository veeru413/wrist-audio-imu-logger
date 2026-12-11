"""Open the watch's USB serial port WITHOUT resetting it (keep DTR/RTS low)."""
import serial, time

def open_noreset(port, timeout=0.2):
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = port, 115200, timeout
    s.dtr = False
    s.rts = False
    s.open()
    time.sleep(0.1)
    return s
