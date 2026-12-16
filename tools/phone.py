#!/usr/bin/env python3
"""Simulated cellular module with a phone at the other end of the line.

Keeps running and takes any number of calls from gsm_device. Keys: a answer, d decline, h hang up, q quit.
Each answered call is played on your speakers and saved as calls/call-001.wav and so on.

The module's buffering and timing are assumptions, NOT measured A7602E-H behaviour.
"""
import argparse, atexit, os, select, shlex, shutil, signal, subprocess, sys, termios, time, tty, wave
from pathlib import Path

FRAME = 640                                 # 20 ms at 16 kHz, 16-bit
PLAYERS = [["pacat", "--raw", "--format=s16le", "--rate=16000", "--channels=1", "--latency-msec=100"],
           ["aplay", "-q", "-t", "raw", "-f", "S16_LE", "-r", "16000", "-c", "1"],
           ["ffplay", "-loglevel", "quiet", "-nodisp", "-autoexit", "-fflags", "nobuffer", "-probesize", "32",
            "-f", "s16le", "-ar", "16000", "-ch_layout", "mono", "-i", "-"]]


def say(text):
    print(text + ("\r" if sys.stdin.isatty() else ""), flush=True)


def port(link):
    master, slave = os.openpty()
    tty.setraw(slave)
    if os.path.islink(link):
        os.unlink(link)
    os.symlink(os.ttyname(slave), link)
    os.set_blocking(master, False)
    atexit.register(lambda: os.path.islink(link) and os.unlink(link))
    return master, slave                    # the slave stays open, so the device can restart and reconnect


def read(fd):
    try:
        return os.read(fd, 65536)
    except BlockingIOError:
        return b""


class Speaker:
    """Feeds a command-line audio player. Tries the next one if a player does not survive."""

    def __init__(self, custom, enabled):
        self.options = [shlex.split(custom)] if custom else [p for p in PLAYERS if shutil.which(p[0])]
        self.proc, self.enabled = None, enabled
        if enabled and not self.options:
            say("No audio player found (pacat, aplay or ffplay). Calls are only saved as WAV files.")

    def start(self):
        if self.enabled and self.options:
            self.proc = subprocess.Popen(self.options[0], stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                                         stderr=subprocess.DEVNULL, start_new_session=True)
            os.set_blocking(self.proc.stdin.fileno(), False)

    def play(self, pcm):
        if not self.proc:
            return
        if self.proc.poll() is not None:
            failed = self.options.pop(0)[0]
            self.proc = None
            say(f"{failed} cannot play audio" + (f", trying {self.options[0][0]}" if self.options else
                                                 ". Calls are still saved as WAV files."))
            self.start()
            return
        try:
            os.write(self.proc.stdin.fileno(), pcm)
        except (BlockingIOError, BrokenPipeError):
            pass

    def stop(self):
        if self.proc:
            try:
                self.proc.stdin.close()     # the player finishes what it has and exits
            except BrokenPipeError:
                pass
            self.proc = None


ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--at", default="/tmp/gsm_at")
ap.add_argument("--pcm", default="/tmp/gsm_pcm")
ap.add_argument("--calls", type=Path, default=Path("calls"), help="folder for the recordings")
ap.add_argument("--auto-answer", type=float, metavar="S", help="answer by itself after S seconds")
ap.add_argument("--auto-decline", type=float, metavar="S")
ap.add_argument("--hangup-after", type=float, metavar="S", help="hang up S seconds after answering")
ap.add_argument("--no-audio", action="store_true", help="only save WAV files")
ap.add_argument("--player", help="audio player command that reads raw 16 kHz 16-bit mono PCM")
ap.add_argument("--clock-percent", type=float, default=0.0, help="module clock error")
ap.add_argument("--buffer-ms", type=int, default=200, help="module transmit buffer")
ap.add_argument("--drop-byte-at", type=int, default=-1, help="lose one byte at this position of each call")
ap.add_argument("--pin", help="the SIM asks for this PIN")
ap.add_argument("--pin-tries", type=int, default=3)
ap.add_argument("--no-spic", action="store_true", help="the module cannot say how many tries are left")
ap.add_argument("--no-sim", action="store_true")
ap.add_argument("--search", type=float, default=0, metavar="S", help="seconds until the network is found")
ap.add_argument("--no-usb-audio", action="store_true", help="firmware without AT+CPCMREG")
ap.add_argument("--silent-pcm", action="store_true", help="send no audio from the phone, so nothing sets the pace")
a = ap.parse_args()

at, _s1 = port(a.at)
pcm, _s2 = port(a.pcm)
period = 0.020 / (1 + a.clock_percent / 100)
speaker = Speaker(a.player, not a.no_audio)
a.calls.mkdir(parents=True, exist_ok=True)
number = max([int(f.stem[5:]) for f in a.calls.glob("call-*.wav") if f.stem[5:].isdigit()], default=0)
keys = sys.stdin.isatty()
if keys:
    old = termios.tcgetattr(0)
    tty.setcbreak(0)
    atexit.register(lambda: termios.tcsetattr(0, termios.TCSADRAIN, old))
for s in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
    signal.signal(s, lambda *_: sys.exit(0))

state = "idle"                              # idle, ringing, active
line = b""
since = next_tick = last_bell = None
txbuf, heard = bytearray(), bytearray()
playing = False
gaps = trailing = lost = received = 0
echo, unlocked, tries = True, not a.pin, a.pin_tries
started = time.monotonic()


def to_device(text):
    try:
        os.write(at, f"\r\n{text}\r\n".encode())
    except BlockingIOError:
        pass                                # nobody is reading: the device is not running


def stop_audio():
    global next_tick
    next_tick = None


def end_call(why):
    """The line is dead. Saves what was heard, if the call was answered."""
    global state, number
    was, state = state, "idle"
    stop_audio()
    if was == "ringing":
        say(f"Call ended, {why}")
    elif was == "active":
        speaker.stop()
        number += 1
        path = a.calls / f"call-{number:03}.wav"
        with wave.open(str(path), "wb") as w:
            w.setnchannels(1); w.setsampwidth(2); w.setframerate(16000)
            w.writeframes(bytes(heard))
        say(f"Call ended, {why}. {len(heard) / 32000:.1f} s saved to {path}; gaps {gaps}, lost bytes {lost}")


def answer():
    global state, since, playing, gaps, trailing, lost, received
    state, since = "active", time.monotonic()
    txbuf.clear(); heard.clear()
    playing = False
    gaps = trailing = lost = received = 0
    speaker.start()
    to_device("VOICE CALL: BEGIN")
    say("Answered. Press h to hang up." if keys else "Answered")


def remote_end(why):
    was = state
    end_call(why)
    to_device("BUSY" if was == "ringing" else "VOICE CALL: END: 000004")


def sim_command(cmd):
    """SIM, network and identity, with answers as in the A76XX AT command manual. Returns False if it is none of these."""
    global echo, unlocked, tries
    ready = unlocked and not a.no_sim
    registered = ready and time.monotonic() - started >= a.search
    answers = {"AT+CMEE=2": [], "AT+CGMM": ["A7602E-H"], "AT+CGMR": ["+CGMR: SIMULATED"],
               "AT+CSQ": ["+CSQ: 20,99"], "AT+CREG?": [f"+CREG: 0,{1 if registered else 2}"],
               "AT+CEREG?": [f"+CEREG: 0,{1 if registered else 2}"],
               "AT+COPS?": ['+COPS: 0,0,"Simulated",7'] if registered else ["+COPS: 0"]}
    if cmd in ("ATE0", "ATE1"):
        echo = cmd == "ATE1"
        to_device("OK")
    elif cmd == "AT+CPCMREG=?":
        to_device("ERROR" if a.no_usb_audio else "+CPCMREG: (0-1)\r\n\r\nOK")
    elif cmd == "AT+SPIC" and not a.no_spic and not a.no_sim:
        to_device(f"+SPIC: {tries},10,0,10\r\n\r\nOK")
    elif cmd.startswith("AT+CPIN") and a.no_sim:
        to_device("+CME ERROR: SIM not inserted")
    elif cmd == "AT+CPIN?":
        to_device(f"+CPIN: {'READY' if unlocked else 'SIM PIN' if tries > 0 else 'SIM PUK'}\r\n\r\nOK")
    elif cmd.startswith("AT+CPIN="):
        if unlocked or tries <= 0:
            to_device("+CME ERROR: operation not allowed")
        elif cmd[8:] == a.pin:
            unlocked, tries = True, 3
            to_device("OK")
            to_device("+CPIN: READY")
        else:
            tries -= 1
            say(f"Wrong SIM PIN, {tries} tries left")
            to_device("+CME ERROR: incorrect password")
    elif cmd in answers:
        to_device("\r\n".join(answers[cmd] + ["", "OK"]).strip())
    else:
        return False
    return True


def command(cmd):
    global state, since, next_tick, last_bell
    if echo:
        os.write(at, cmd.encode() + b"\r")
    if sim_command(cmd):
        return
    if cmd.startswith("ATD"):
        if state != "idle" or not unlocked:
            return to_device("ERROR")
        to_device("OK")
        state, since, last_bell = "ringing", time.monotonic(), 0
        say(f"\nIncoming call for {cmd[3:].rstrip(';')}" + ("   [a] answer  [d] decline" if keys else ""))
    elif cmd == "AT+CHUP":
        if state != "idle":
            end_call("hung up by the device")
            to_device("VOICE CALL: END: 000000")
        to_device("OK")
    elif cmd.startswith("AT+CPCM") and a.no_usb_audio:
        to_device("ERROR")
    elif cmd == "AT+CPCMREG=1" and state == "active":
        next_tick = time.monotonic()
        to_device("OK")
    elif cmd == "AT+CPCMREG=0":
        stop_audio()
        to_device("OK")
    elif cmd in ("AT", "AT+CPCMFRM=1"):
        to_device("OK")
    else:
        to_device("ERROR")


say("Phone is ready. Start the device with ./gsm_device --fs library.lfs" + ("   [q] quit" if keys else ""))
while True:
    t = time.monotonic()
    select.select([at, pcm] + ([0] if keys else []), [], [], max(0, min(0.02, (next_tick or t + 0.02) - t)))
    t = time.monotonic()

    if keys and select.select([0], [], [], 0)[0]:
        k = os.read(0, 1).lower()
        if k == b"q":
            break
        if k == b"a" and state == "ringing":
            answer()
        elif k == b"d" and state == "ringing":
            remote_end("declined")
        elif k == b"h" and state == "active":
            remote_end("you hung up")

    line += read(at)
    while b"\r" in line:
        cmd, line = line.split(b"\r", 1)
        command(cmd.strip().decode(errors="replace").upper())

    if state == "ringing":
        if keys and t - last_bell > 2:
            last_bell = t
            print("\a", end="", flush=True)
        if a.auto_answer is not None and t - since >= a.auto_answer:
            answer()
        elif a.auto_decline is not None and t - since >= a.auto_decline:
            remote_end("declined")
    elif state == "active" and a.hangup_after and t - since >= a.hangup_after:
        remote_end("you hung up")

    data = read(pcm)
    if data and state == "active":
        if received <= a.drop_byte_at < received + len(data):
            i = a.drop_byte_at - received
            data, received = data[:i] + data[i + 1:], received + 1
        received += len(data)
        txbuf += data
        room = a.buffer_ms * 32
        if len(txbuf) > room:
            lost += len(txbuf) - room
            del txbuf[room:]
    while next_tick is not None and t >= next_tick:
        next_tick += period
        try:
            if not a.silent_pcm:
                os.write(pcm, bytes(FRAME)) # the person on the phone says nothing
        except BlockingIOError:
            pass
        playing = playing or len(txbuf) >= 2 * FRAME
        if playing and len(txbuf) >= FRAME:
            frame = bytes(txbuf[:FRAME])
            del txbuf[:FRAME]
            gaps, trailing = gaps + trailing, 0
        elif playing:
            frame = bytes(FRAME)
            trailing += 1                   # only counts as a gap if more audio follows
        else:
            continue
        heard += frame
        speaker.play(frame)
