#!/usr/bin/env python3
"""Simulated cellular module: an AT port and a PCM port on pseudo-terminals.

It answers the AT commands the streamer uses, produces and consumes PCM at its own clock,
and records what the called person would hear. Its buffering and timing are assumptions,
NOT measured A7602E-H behaviour.
"""
import argparse, os, select, time, tty, wave

FRAME = 640


def port(link):
    master, slave = os.openpty()
    tty.setraw(slave)
    if os.path.islink(link):
        os.unlink(link)
    os.symlink(os.ttyname(slave), link)
    os.set_blocking(master, False)
    return master, slave                    # the slave stays open so that the streamer can reconnect


def read(fd):
    try:
        return os.read(fd, 65536)
    except BlockingIOError:
        return b""


ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--at", default="/tmp/gsm_at")
ap.add_argument("--pcm", default="/tmp/gsm_pcm")
ap.add_argument("--wav", default="call.wav")
ap.add_argument("--ring-s", type=float, default=1.0)
ap.add_argument("--clock-percent", type=float, default=0.0, help="module clock error, exaggerated on purpose")
ap.add_argument("--buffer-ms", type=int, default=200, help="module transmit buffer")
ap.add_argument("--hangup-after", type=float, default=0.0)
ap.add_argument("--drop-byte-at", type=int, default=-1, help="lose one byte at this position")
a = ap.parse_args()

at, _s1 = port(a.at)
pcm, _s2 = port(a.pcm)
period = 0.020 / (1 + a.clock_percent / 100)
line, txbuf, heard = b"", bytearray(), bytearray()
answer_at = started = next_tick = None
playing = False
underruns = trailing = overflow = received = 0
print("ready", flush=True)

while True:
    t = time.monotonic()
    select.select([at, pcm], [], [], max(0, min(0.02, (next_tick or t + 0.02) - t)))
    t = time.monotonic()

    line += read(at)
    ended = False
    while b"\r" in line:
        cmd, line = line.split(b"\r", 1)
        cmd = cmd.strip().decode()
        reply = "OK"
        if cmd.startswith("ATD"):
            answer_at = t + a.ring_s
        elif cmd == "AT+CPCMREG=1":
            started = next_tick = t
        elif cmd == "AT+CPCMREG=0":
            next_tick = None
            ended = True
        elif cmd not in ("AT", "AT+CPCMFRM=1", "AT+CHUP"):
            reply = "ERROR"
        os.write(at, f"\r\n{reply}\r\n".encode())
    if answer_at and t >= answer_at:
        answer_at = None
        os.write(at, b"\r\nVOICE CALL: BEGIN\r\n")
    if a.hangup_after and started and t - started > a.hangup_after:
        a.hangup_after = 0
        os.write(at, b"\r\nVOICE CALL: END: 000004\r\n")

    data = read(pcm)
    if data:
        if received <= a.drop_byte_at < received + len(data):
            i = a.drop_byte_at - received
            data, received = data[:i] + data[i + 1:], received + 1
        received += len(data)
        txbuf += data
        room = a.buffer_ms * 32
        if len(txbuf) > room:
            overflow += len(txbuf) - room
            del txbuf[room:]
    while next_tick is not None and t >= next_tick:
        next_tick += period
        try:
            os.write(pcm, bytes(FRAME))     # what the remote person says: silence
        except BlockingIOError:
            pass
        playing = playing or len(txbuf) >= 2 * FRAME
        if playing and len(txbuf) >= FRAME:
            heard += txbuf[:FRAME]
            del txbuf[:FRAME]
            underruns, trailing = underruns + trailing, 0
        elif playing:
            trailing += 1               # only counts if more audio follows
            heard += bytes(FRAME)
    if ended:
        break

with wave.open(a.wav, "wb") as w:
    w.setnchannels(1); w.setsampwidth(2); w.setframerate(16000)
    w.writeframes(bytes(heard))
print(f"module: received {received} bytes, underruns {underruns}, overflow bytes {overflow}, "
      f"still buffered {len(txbuf)}", flush=True)
time.sleep(0.5)                             # let the streamer read the last replies
while True:
    line = read(at)
    if not line:
        break
    os.write(at, b"\r\nOK\r\n")
    time.sleep(0.1)
