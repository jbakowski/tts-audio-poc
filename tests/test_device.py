#!/usr/bin/env python3
"""Drives the simulated device over its UART, with the simulated phone at the other end."""
import os, pty, random, re, select, struct, subprocess, sys, tempfile, time, wave
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import pack
from messages import CATEGORIES

DEVICE = ROOT / os.environ.get("GSM_DEVICE", "gsm_device")
tmp_dir = tempfile.TemporaryDirectory()
T = Path(tmp_dir.name)


started = []


def check(ok, what, detail=""):
    if not ok:
        raise AssertionError(f"{what}\n{detail}")


class Phone:
    def __init__(self, name, *args):
        self.dir = T / name
        self.dir.mkdir(exist_ok=True)
        self.ports = ["--at", str(self.dir / "at"), "--pcm", str(self.dir / "pcm")]
        self.start(*args)

    def start(self, *args):
        self.log = open(self.dir / "phone.log", "a")
        self.p = subprocess.Popen([sys.executable, str(ROOT / "tools/phone.py"), *self.ports, "--no-audio",
                                   "--calls", str(self.dir / "calls"), *map(str, args)],
                                  stdin=subprocess.DEVNULL, stdout=self.log, stderr=self.log)
        started.append(self.p)
        while not (self.dir / "pcm").is_symlink():
            check(self.p.poll() is None, "the phone did not start", (self.dir / "phone.log").read_text())
            time.sleep(0.02)

    def stop(self):
        self.p.terminate()
        self.p.wait()
        self.log.close()

    def recordings(self):
        return sorted((self.dir / "calls").glob("call-*.wav"))

    def heard(self, n=-1):
        with wave.open(str(self.recordings()[n])) as w:
            return w.readframes(w.getnframes())


class Device:
    """Plain UART over pipes: commands in, lines out."""

    def __init__(self, phone, image, *args):
        self.p = subprocess.Popen([str(DEVICE), "--fs", str(image), *(phone.ports if phone else ["--at", "/none"]),
                                   *map(str, args)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT)
        started.append(self.p)
        self.out, self.pos = "", 0

    def pump(self, timeout):
        if select.select([self.p.stdout], [], [], timeout)[0]:
            data = os.read(self.p.stdout.fileno(), 65536)
            check(data, "the device stopped", self.out[-2000:])
            self.out += data.decode(errors="replace")

    def wait(self, pattern, timeout=15):
        """Waits for a line matching the pattern, after everything already consumed."""
        end = time.monotonic() + timeout
        while True:
            m = re.compile(pattern, re.M).search(self.out, self.pos)
            if m and "\n" in self.out[m.end():]:
                self.pos = self.out.index("\n", m.end()) + 1
                return m
            check(time.monotonic() < end, f"no /{pattern}/ within {timeout} s", self.out[-2000:])
            self.pump(0.05)

    def write(self, text):
        self.p.stdin.write(text.encode() if isinstance(text, str) else text)
        self.p.stdin.flush()

    def cmd(self, text, expect="OK", timeout=15):
        start = self.pos
        self.write(text + "\n")
        m = self.wait(r"^(OK|ERROR: .*)$", timeout)
        check(m[1].startswith(expect), f"'{text}' answered {m[1]}", self.out[-1500:])
        return self.out[start:m.start()]

    def call(self, ids, expect="finished", timeout=60):
        self.cmd("call {} {} {}".format(*ids))
        return self.wait(rf"^\+CALL: ended, {expect}", timeout)

    def stop(self):
        self.p.stdin.close()
        check(self.p.wait(5) == 0, "bad exit code", self.out[-2000:])


def decode(data):
    """IMA ADPCM in Python, independent of the C decoder."""
    pred = idx = 0
    out = []
    for byte in data:
        for n in (byte & 15, byte >> 4):
            d = ((2 * (n & 7) + 1) * pack.STEP[idx]) >> 3
            pred = max(-32768, min(32767, pred - d if n & 8 else pred + d))
            idx = max(0, min(88, idx + pack.INDEX[n & 7]))
            out.append(pred)
    return struct.pack(f"<{len(out)}h", *out)


def silence(ms):
    return bytes(ms * 32)


LIB, IMAGE = T / "library", T / "library.lfs"
PCM = {}


def message(ids, repeats=1, lead_in=1000):
    """What the phone must hear, sample by sample. Unknown clips are skipped."""
    clips = [PCM[k] for k in zip(CATEGORIES, ids) if k in PCM]
    once = silence(200).join(clips)
    return silence(lead_in) + silence(1500).join([once] * repeats)


def heard_exactly(phone, ids, **kw):
    want, got = message(ids, **kw), phone.heard()
    check(got[:len(want)] == want, f"audio of {ids} differs", f"{len(got)} bytes heard, {len(want)} expected")
    check(not any(got[len(want):]), f"noise after the message {ids}")


# ---- tests, each with its own phone and device ----

def test_filesystem():
    d = Device(None, IMAGE)
    files = {f"{f.parent.name}/{f.name}": f.stat().st_size for f in (LIB / "audio").rglob("*.*")}
    tree = d.cmd("tree")
    for name, size in files.items():
        check(re.search(rf"{name.split('/')[1]} +{size}\n", tree), f"{name} missing from tree", tree)
    check(f"4 folders, {len(files)} files" in tree, "tree totals", tree)
    check(len(re.findall(r" bytes  ok  +\S", d.cmd("list"))) == len(PCM), "list")
    d.cmd("cd audio/../audio/./alarm")
    check("/audio/alarm\n" in d.cmd("pwd"), "cd and pwd")
    check(d.cmd("ls").split() == [w for f in sorted((LIB / "audio/alarm").iterdir()) for w in (str(f.stat().st_size), f.name)], "ls")
    d.cmd("cd ../../../..")
    check(d.cmd("pwd") == "/\n", "cd stops at the root")
    check(d.cmd("info area 1").split("\n", 1)[1] == d.cmd("info /audio/area/001.ima").split("\n", 1)[1], "info by number and by path")
    dump = d.cmd("hexdump /audio/area/001.ima 64 4096")
    data = bytes.fromhex("".join(l[10:57].replace(" ", "") for l in dump.splitlines()))
    check(data == (LIB / "audio/area/001.ima").read_bytes()[64:64 + 4096], "hexdump")
    d.cmd("ls /nope", "ERROR: no such")
    d.cmd("cd /audio/area/001.ima", "ERROR: not a folder")
    d.cmd("hexdump /audio", "ERROR: that is a folder")
    d.cmd("call 1 2 3", "ERROR: the module is not ready")
    d.stop()


def test_cat():
    tree = T / "cat"
    (tree / "audio/area").mkdir(parents=True)
    (tree / "audio/area/001.ima").write_bytes((LIB / "audio/area/001.ima").read_bytes())
    set_id = pack.write_manifest(tree)
    text = "Wejście główne\r\n\n" + "zażółć gęślą jaźń " * 40 + "\nlast line, no newline"
    (tree / "notes.txt").write_bytes(text.encode())
    (tree / "empty").write_bytes(b"")
    (tree / "late.bin").write_bytes(b"text first, " * 20 + b"\x1b[2Jthen not")
    pack.build_image(tree, T / "cat.lfs")
    d = Device(None, T / "cat.lfs")
    d.cmd("sim wait")                                       # no start-up messages in between
    out = d.cmd("cat notes.txt")
    check("\ufffd" not in out and out.startswith("Wejście główne\n\nzażółć") and out.endswith("\nlast line, no newline\n"), "text", out)
    check(out.replace("\n", "") == text.replace("\r", "").replace("\n", ""), "nothing lost in long lines", out)
    check(d.cmd("cat empty") == "", "an empty file")
    d.cmd("cat late.bin", "ERROR: not a text file")
    check("\x1b" not in d.out, "no control characters reach the terminal")
    out = d.cmd("cat audio/manifest.bin")
    check(f"set {set_id:08x}, 1 clips" in out and re.search(r"^area +1 +14144 bytes  crc 6b4ce1ec$", out, re.M), "the manifest", out)
    check('"Building complex number four"' in d.cmd("cat area 1"), "a clip")
    d.cmd("cat audio", "ERROR: that is a folder")
    d.cmd("cat nope", "ERROR: no such")
    d.cmd("cat", "ERROR: usage")
    d.stop()


def test_bad_input():
    d = Device(None, IMAGE)
    d.cmd("frobnicate", "ERROR: unknown")
    d.cmd("call", "ERROR: usage")
    d.cmd("call 1 2", "ERROR: usage")
    d.cmd("call 1 2 x", "ERROR: clip")
    d.cmd("call 1 2 99999", "ERROR: clip")
    d.cmd("call 1 2 -1", "ERROR: clip")
    d.cmd("call 1 2 1 +48;AT", "ERROR: bad phone")
    d.cmd("a b c d e f g h i j", "ERROR: too many")
    d.cmd("x" * 500, "ERROR: line too long")
    d.cmd("ls " + "a/" * 55, "ERROR")
    d.cmd("hangup", "ERROR: no call")
    d.cmd("rm zone", "ERROR")
    d.cmd("rm door 1", "ERROR: usage")
    d.cmd("rm a 1", "ERROR: usage")                         # area or alarm?
    d.cmd("info z 1")
    rnd = random.Random(3)
    d.write(bytes(b for b in (rnd.randrange(256) for _ in range(5000)) if b not in (3, 4, 21)) + b"\n\n")
    d.write("info area 1\n")
    d.wait(r"^gap after 200 ms")                            # everything before this was answered too
    d.wait(r"^OK$")
    check("9 clips, 0 damaged" in d.cmd("list"), "still alive after random bytes")
    d.stop()


def test_combinations():
    """Back-to-back calls with random clips, while the shell keeps the filesystem busy."""
    ph = Phone("combo", "--auto-answer", 0.1)
    d = Device(ph, IMAGE)
    d.wait(r"\[module\] ready")
    d.cmd("set repeats 1")
    rnd = random.Random(1)
    short = [i for (c, i) in PCM if c == "alarm" and len(PCM[c, i]) < 5 * 32000]
    for n in range(14):
        ids = (rnd.choice([1, 2, 3]), rnd.choice([1, 2, 3, 9]), rnd.choice(short))
        d.cmd("call {} {} {}".format(*ids))
        d.wait(r"^\+CALL: playing")
        d.cmd("call 1 1 1", "ERROR: a call is in progress")
        for c in rnd.sample(["list", "tree", "df", "hexdump /audio/alarm/003.ima 0 4096", "stats", "status", "help"], 4):
            d.cmd(c)
        d.wait(r"^\+CALL: ended, finished")
        check(len(ph.recordings()) == n + 1, "one recording per call")
        heard_exactly(ph, ids)
    check("dropouts" not in d.out.replace("dropouts 0 ms", ""), "no dropouts", d.out[-1500:])
    d.stop()
    ph.stop()


def clock(name, percent):
    """The module's clock is off; pacing by incoming audio has to follow it."""
    ph = Phone(name, "--auto-answer", 0.3, "--clock-percent", percent)
    d = Device(ph, IMAGE)
    d.wait(r"\[module\] ready")
    d.call((1, 2, 3), timeout=90)
    heard_exactly(ph, (1, 2, 3), repeats=2)
    check("gaps 0, lost bytes 0" in (ph.dir / "phone.log").read_text(), "no gaps at the module")
    d.stop()
    ph.stop()


def test_module_clock_fast():
    clock("fast", 5)


def test_module_clock_slow():
    clock("slow", -5)


def hangups(name, phone_args, delays, from_device):
    ph = Phone(name, *phone_args)
    d = Device(ph, IMAGE)
    d.wait(r"\[module\] ready")
    d.cmd("set repeats 1")
    d.cmd("set lead-in 0")
    for ms in delays:
        if not from_device:
            ph.stop()
            ph.start("--auto-answer", 0.1, "--hangup-after", max(ms, 1) / 1000)
            d.wait(r"\[module\] ready")
        d.cmd("call 1 1 2")
        mark = d.pos
        if from_device:
            time.sleep(ms / 1000)
            d.write("hangup\n")
            d.wait(r"^(OK|ERROR: no call)$")
            d.pos = mark                                    # the message may have ended just before
        d.wait(r"^\+CALL: ended", 10)
        time.sleep(0.02)
        d.pump(0)
        d.pos = len(d.out)
        check("idle" in d.cmd("status"), f"idle after a hang-up at {ms} ms")
    if not from_device:
        ph.stop()
        ph.start("--auto-answer", 0.1)
        d.wait(r"\[module\] ready")
    d.call((1, 1, 2))                                       # nothing was left in a bad state
    heard_exactly(ph, (1, 1, 2), lead_in=0)
    d.stop()
    ph.stop()


def test_hangup_by_device():
    hangups("hang1", ["--auto-answer", 0.1], [*range(0, 260, 8), 1000, 3000, *range(4000, 4900, 75)], True)


def test_hangup_by_phone():
    hangups("hang2", ["--auto-answer", 0.1], [1, 5, 20, 40, 80, 500, *range(3900, 4600, 100)], False)


def test_not_answered():
    ph = Phone("decline", "--auto-decline", 0.2)
    d = Device(ph, IMAGE, "--ring-timeout", 1)
    d.wait(r"\[module\] ready")
    d.call((1, 1, 1), "declined")
    ph.stop()
    ph.start()
    d.wait(r"\[module\] disconnected")
    d.wait(r"\[module\] ready")
    d.call((1, 1, 1), "no answer")
    check("idle" in d.cmd("status") and not ph.recordings(), "nothing played")
    d.stop()
    ph.stop()


def test_module_lost():
    ph = Phone("lost", "--auto-answer", 0.1)
    d = Device(ph, IMAGE)
    d.wait(r"\[module\] ready")
    d.cmd("call 1 2 3")
    d.wait(r"^\+CALL: playing")
    time.sleep(0.5)
    ph.stop()
    d.wait(r"^\+CALL: ended, module disconnected")
    d.cmd("call 1 2 3", "ERROR: the module is not ready")
    ph.start("--auto-answer", 0.1)
    d.wait(r"\[module\] ready")
    d.cmd("set repeats 1")
    d.call((3, 3, 2))
    heard_exactly(ph, (3, 3, 2))
    d.stop()
    ph.stop()


def test_flash_busy():
    ph = Phone("busy", "--auto-answer", 0.1)
    d = Device(ph, IMAGE)
    d.wait(r"\[module\] ready")
    d.cmd("set repeats 1")
    for at in (0.2, 1.2, 2.1):                              # 600 ms: the buffers cover it
        d.cmd("call 1 2 2")
        d.wait(r"^\+CALL: playing")
        time.sleep(at)
        d.cmd("sim flash-busy 600")
        d.write("list\n")                                   # a task that waits for the flash, holding the store
        d.wait(r"^\+CALL: ended, finished")
        d.pos = len(d.out)
        heard_exactly(ph, (1, 2, 2))
    check("of dropouts" not in d.out, "600 ms is covered", d.out[-1500:])
    d.cmd("call 1 2 2")
    d.wait(r"^\+CALL: playing")
    time.sleep(1.2)
    d.cmd("sim flash-busy 1500")
    d.wait(r"^\+CALL: ended, finished")
    ms = int(d.wait(r"^\+CALL: (\d+) ms of dropouts")[1])
    want, got = message((1, 2, 2)), ph.heard()
    tail = want[-32000:]
    check(400 < ms < 1500 and tail in got, "the audio after a dropout is intact", f"{ms} ms")
    d.stop()
    ph.stop()


def changed_library(name):
    """A library where zone 3 holds other audio and zone 4 is new."""
    out = T / name
    for f in (LIB / "audio").glob("*/*.ima"):
        (out / "audio" / f.parent.name).mkdir(parents=True, exist_ok=True)
        (out / "audio" / f.parent.name / f.name).write_bytes(f.read_bytes())
    for target, source in (("zone/003", "area/002"), ("zone/004", "alarm/002")):
        (out / f"audio/{target}.ima").write_bytes((LIB / f"audio/{source}.ima").read_bytes())
    pack.write_manifest(out)
    return out


def test_damage_and_upload():
    ph = Phone("upload", "--auto-answer", 0.1)
    d = Device(ph, IMAGE)
    d.wait(r"\[module\] ready")
    d.cmd("set repeats 1")
    d.cmd("sim corrupt zone 2")
    check("9 clips, 1 damaged" in d.cmd("list"), "list finds the damage")
    d.cmd("call 1 2 2")
    d.wait(r"^\+CALL: 1 clip\(s\) missing or damaged, skipped")
    d.wait(r"^\+CALL: ended, finished")
    heard_exactly(ph, (1, 99, 2))

    new = changed_library("changed")                        # the upload starts first, then a call interrupts it
    d.cmd(f"sim sync {new}")
    d.cmd("call 1 1 2")
    d.wait(r"^\+UPLOAD: paused")
    d.cmd("rm area 3", "ERROR: clips are in use")
    d.wait(r"^\+CALL: ended, finished")
    heard_exactly(ph, (1, 1, 2))
    d.wait(r"^\+UPLOAD: done, 3 sent, 7 unchanged, 0 removed", 30)
    check("10 clips, 0 damaged" in d.cmd("list"), "repaired and complete")
    d.cmd("call 1 4 2")
    d.wait(r"^\+CALL: ended, finished")
    want = silence(1000) + silence(200).join([PCM["area", 1], PCM["alarm", 2], PCM["alarm", 2]])
    check(ph.heard()[:len(want)] == want, "the new clip plays")
    d.cmd("rm zone 4")
    d.cmd(f"sim save {T / 'saved.lfs'}")
    subprocess.run([sys.executable, "-m", "littlefs", "extract", str(T / "saved.lfs"), str(T / "saved"), "--block-size", "4096",
                    "--name-max", "31"], check=True, stdout=subprocess.DEVNULL)
    (new / "audio/zone/004.ima").unlink()
    files = lambda root: {f.relative_to(root): f.read_bytes() for f in root.rglob("*.ima")}
    check(files(T / "saved") == files(new), "a saved partition opens with littlefs-python")
    d.stop()
    ph.stop()


def test_partial_update():
    """Clips are changed, added and removed while the device is running and being used."""
    ph = Phone("partial", "--auto-answer", 0.1)
    d = Device(ph, IMAGE)
    d.cmd("sim wait")                                       # module ready, start-up check done
    check(re.search(r"^\[boot\] set [0-9a-f]{8}, 9 clips, complete", d.out, re.M), "complete at the start", d.out)
    d.cmd("set repeats 1")
    new = changed_library("partial")                        # zone 3 changed, zone 4 added
    (new / "audio/area/003.ima").unlink()                   # and area 3 removed
    set_id = pack.write_manifest(new)

    # Starts during a call: waits for it, and the call is not disturbed.
    d.cmd("call 1 3 2")
    d.wait(r"^\+CALL: playing")
    d.cmd(f"sim sync {new}")
    d.wait(r"^\+UPLOAD: paused, clips are in use")
    d.wait(r"^\+CALL: ended, finished")
    heard_exactly(ph, (1, 3, 2))
    m = d.wait(r"^\+UPLOAD: new set ([0-9a-f]{8}), 9 clips")
    check(int(m[1], 16) == set_id, "the set has the number pack.py gave it")
    d.wait(r"^\+UPLOAD: area 3 removed")
    d.wait(r"^\+UPLOAD: done, 2 sent, 7 unchanged, 1 removed", 30)
    check(f"set {set_id:08x}, 9 clips, complete, all audio checked" in d.cmd("verify full"), "complete")
    d.cmd("call 1 3 2")                                     # without a restart
    d.wait(r"^\+CALL: ended, finished")
    want = silence(1000) + silence(200).join([PCM["area", 1], PCM["area", 2], PCM["alarm", 2]])
    check(ph.heard()[:len(want)] == want, "the next call has the new clip")

    before = d.out.count("stored")
    d.cmd(f"sim sync {new}")                                # the same set again: nothing is written
    d.wait(r"^\+UPLOAD: done, 0 sent, 9 unchanged, 0 removed", 30)
    check(d.out.count("stored") == before, "nothing to do")

    # The power fails during the first clip. The device says so, plays what it has, and finishes later.
    d.cmd("sim timing worst")
    d.cmd("sim power-cut 12")
    d.cmd(f"sim sync {LIB}")                                # back to the old set: area 3, zone 3
    d.wait(r"^\[boot\] restarted after a power cut", 30)
    d.cmd("sim wait")
    check(re.search(r"^\[boot\] set [0-9a-f]{8} INCOMPLETE: [12] of 9 clips to go", d.out, re.M), "noticed at the start", d.out)
    check("INCOMPLETE" in d.cmd("verify"), "verify agrees")
    d.cmd("set repeats 1")
    d.cmd("call 1 3 2")
    d.wait(r"^\+CALL: zone 3 is not the version in the manifest, playing it anyway")
    d.wait(r"^\+CALL: ended, finished")
    check(ph.heard()[:len(want)] == want, "it still plays")
    d.cmd("sim power-cut 100000")
    d.cmd(f"sim sync {LIB}")
    d.wait(r"^\+UPLOAD: done", 60)
    d.cmd("call 1 3 2")
    d.wait(r"^\+CALL: ended, finished")
    heard_exactly(ph, (1, 3, 2))
    check("not the version" not in d.out[d.out.rindex("+UPLOAD: done"):], "up to date again")

    # A folder that does not match its manifest, or has none.
    (new / "audio/zone/004.ima").write_bytes((LIB / "audio/zone/001.ima").read_bytes())
    d.cmd(f"sim sync {new}")
    d.wait(r"^\+UPLOAD: zone 4 rejected")
    d.wait(r"^\+UPLOAD: INCOMPLETE")
    check("zone    4  missing" in d.cmd("verify"), "verify names the clip")
    (new / "audio/manifest.bin").unlink()
    d.cmd(f"sim sync {new}")
    d.wait(r"^\+UPLOAD: failed, no manifest")
    d.cmd("sim corrupt area 1")                             # only the full check reads the audio
    check("area    1  DAMAGED" not in d.cmd("verify"), "quick")
    check("area    1  DAMAGED" in d.cmd("verify full"), "full")
    d.stop()
    ph.stop()


def test_power_cuts():
    d = Device(None, IMAGE, "--timing", "off")
    new = changed_library("cuts")
    for n in [*range(0, 60, 4), 80, 100, 120]:
        d.cmd("rm zone 4", "")                                 # make work for the next upload
        d.cmd("sim corrupt zone 3", "")
        d.cmd(f"sim power-cut {n}")
        d.cmd(f"sim sync {new}")
        m = d.wait(r"^(\[boot\] restarted after a power cut|\+UPLOAD: done)", 30)
        if m[1].startswith("[boot]"):
            d.wait(r"^\[boot\] littlefs mounted")
        damaged = re.search(r"(\d+) clips, (\d+) damaged", d.cmd("list"))
        check(int(damaged[1]) >= 9 and int(damaged[2]) <= 1, f"after a cut at write {n}", damaged[0])
        d.cmd("sim power-cut 100000")                       # disarm
        d.cmd(f"sim sync {new}")
        d.wait(r"^\+UPLOAD: done, \d+ sent, \d+ unchanged, 0 removed", 30)
        check("10 clips, 0 damaged" in d.cmd("list"), f"upload completes after a cut at write {n}")
    check(d.out.count("power lost during a flash write") >= 10, "the power really failed")
    d.stop()


def test_reboot_during_call():
    ph = Phone("reboot", "--auto-answer", 0.1)
    d = Device(ph, IMAGE)
    d.wait(r"\[module\] ready")
    d.cmd("rm area 3")
    for _ in range(3):
        d.cmd("call 1 2 3")
        d.wait(r"^\+CALL: playing")
        time.sleep(0.4)
        d.write("sim reboot\n")
        d.wait(r"^\[boot\] restarted")
        d.wait(r"^\[module\] ready")
    check("8 clips, 0 damaged" in d.cmd("list"), "flash keeps its contents across a reboot")
    d.cmd("set repeats 1")
    d.call((2, 1, 2))
    heard_exactly(ph, (2, 1, 2))
    check((ph.dir / "phone.log").read_text().count("hung up by the device") == 4, "the old call is ended after a reboot")
    d.stop()
    ph.stop()


def test_unreadable_image():
    (T / "junk.lfs").write_bytes(os.urandom(200000))
    ph = Phone("junk", "--auto-answer", 0.1)
    d = Device(ph, T / "junk.lfs")
    d.wait(r"littlefs does not mount")
    d.wait(r"\[module\] ready")
    d.cmd("ls", "ERROR: littlefs is not mounted")
    d.call((1, 1, 1))
    check(any(ph.heard()[32000:]), "the fallback tone plays")
    d.stop()
    ph.stop()


def test_terminal():
    """As a person sees it: prompt, echo, editing, history, and events that do not garble the line."""
    ph = Phone("tty", "--auto-answer", 0.3)
    pid, fd = pty.fork()
    if pid == 0:
        os.execv(str(DEVICE), [str(DEVICE), "--fs", str(IMAGE), *ph.ports])
    seen = ""

    def until(text, timeout=10):
        nonlocal seen
        end = time.monotonic() + timeout
        while text not in seen:
            check(time.monotonic() < end, f"{text!r} not on screen", repr(seen[-1500:]))
            if select.select([fd], [], [], 0.05)[0]:
                seen += os.read(fd, 65536).decode(errors="replace")
        before, seen = seen.split(text, 1)
        return before

    until("[module] ready")
    until("gsm:/> ")
    os.write(fd, b"cd audiox\x7f\r")
    until("cd audiox\b \b\r\n")
    until("gsm:/audio> ")
    os.write(fd, b"pwd\r")
    until("/audio\r\nOK\r\n")
    until("gsm:/audio> ")
    os.write(fd, b"\x1b[A\x1b[A")                           # up twice: cd audio
    until("gsm:/audio> cd audio")
    os.write(fd, b"\x03")
    until("gsm:/audio> ")
    os.write(fd, b"call 1 1 2\r")
    until("+CALL: dialling")
    until("gsm:/audio> ")
    os.write(fd, b"stat")                                   # half a command when the event arrives
    until("+CALL: answered\r\n")
    until("gsm:/audio> stat")
    os.write(fd, b"us\r")
    until("to +48000000000")
    os.write(fd, b"hangup\r")
    until("+CALL: ended, hung up by device")
    os.write(fd, b"\x04")
    check(os.waitpid(pid, 0)[1] == 0, "Ctrl-D exits")
    os.close(fd)
    ph.stop()


def test_tab_completion():
    ph = Phone("tab", "--auto-answer", 0.1)
    pid, fd = pty.fork()
    if pid == 0:
        os.execv(str(DEVICE), [str(DEVICE), "--fs", str(IMAGE), *ph.ports])
    screen = ""

    def type_(keys, expect, timeout=10):
        """Types, then waits for the text on screen after that moment."""
        nonlocal screen
        screen = ""
        os.write(fd, keys.encode())
        end = time.monotonic() + timeout
        while expect not in screen:
            check(time.monotonic() < end, f"{keys!r}: {expect!r} not on screen", repr(screen[-1500:]))
            if select.select([fd], [], [], 0.05)[0]:
                screen += os.read(fd, 65536).decode(errors="replace")

    clear = lambda: type_("\x03", "gsm:/> ")
    type_("", "[module] ready")
    type_("he\t", "he")                                     # help or hexdump: lists both
    type_("\t", "gsm:/> he")
    check("show raw file contents" in screen and "this text" in screen, "commands with their help", screen)
    type_("x\t", "dump ")
    type_("/au\t", "dio/")
    type_("z\t", "one/")
    type_("002\t", ".ima ")
    type_("0 16\r", "00000000  43 4c 49 50")
    type_("\r", "gsm:/> ")
    type_("cal\t", "l ")
    type_("\t", "gsm:/> call ")                             # every area, with what it says
    check(re.search(r"1 +Building complex number four\r\n +2 +North warehouse", screen), "areas by name", screen)
    type_("1 \t", "gsm:/> call 1 ")
    check(re.search(r"2 +Server room, ground floor", screen), "zones by name", screen)
    type_("2\t", " ")
    type_("\t", "gsm:/> call 1 2 ")
    check("Burglary" in screen and "Fire alarm" in screen, "alarms by name", screen)
    type_("2\r", "+CALL: \"Building complex number four. Server room, ground floor. Fire alarm\"")
    type_("rm \t", "gsm:/> rm ")                            # during the call
    check("area" in screen and "zone" in screen and "alarm" in screen, "categories", screen)
    type_("al\t", "arm ")
    clear()
    type_("sim c\t", "orrupt ")
    type_("z\t", "one ")
    clear()
    type_("cd audio/\t", "gsm:/> cd audio/")
    type_("ar\t", "ea/")
    type_("\t", "\a")                                       # only folders are offered
    type_("\r", "gsm:/audio/area> ")
    type_("info ../zo\t", "ne/")
    clear_here = "gsm:/audio/area> "
    type_("\x03", clear_here)
    type_("xyz\t", "\a")
    type_("\x03", clear_here)
    type_("status\r", "dropouts 0 ms")
    type_("hangup\r", "+CALL: ended")
    type_("\r", clear_here)
    os.write(fd, b"\x04")
    check(os.waitpid(pid, 0)[1] == 0, "Ctrl-D exits")
    os.close(fd)
    ph.stop()


def conf(ph, **settings):
    """A settings file for the simulated module, as for a real one."""
    f = ph.dir / "module.conf"
    f.write_text("".join(f"{k} = {v}\n" for k, v in {"at": ph.ports[1], "pcm": ph.ports[3], "log": ph.dir / "at.log", **settings}.items()))
    f.chmod(0o600)
    return Plain(f)


class Plain:
    """Device(...) takes the ports from here: none, they are in the settings file."""
    def __init__(self, file):
        self.ports = ["--module", str(file)]


def wrong_pins(ph):
    return (ph.dir / "phone.log").read_text().count("Wrong SIM PIN")


def test_sim_pin():
    # The right PIN in the settings: no questions asked, also after a reboot.
    ph = Phone("pin-ok", "--auto-answer", 0.1, "--pin", "4821", "--search", 1.5)
    c = conf(ph, pin=4821, number="+48123456789")
    d = Device(c, IMAGE)
    d.wait(r"^\[module\] entering the SIM PIN")
    d.wait(r"^\[module\] searching for a network")
    d.cmd("call 1 2 2", "ERROR: the module is not ready: searching for a network")
    d.wait(r"^\[module\] network Simulated, LTE, signal -73 dBm")
    d.wait(r"^\[module\] ready")
    d.cmd("set repeats 1")
    d.cmd("call 1 2 2")
    d.wait(r"^\+CALL: ended, finished")
    check("+CALL: dialling +48123456789" in d.out, "the number from the settings")
    heard_exactly(ph, (1, 2, 2))
    check("PIN tries left: 3" in d.cmd("module"), "tries")
    d.cmd("at log on")
    d.cmd("at +csq")
    d.cmd("at AT+CPIN=4821", "ERROR: use 'pin 1234'")
    d.cmd("call 1 2 2 112", "ERROR: bad phone number")
    d.stop()
    log = (ph.dir / "at.log").read_text()
    check("AT+CPIN=****" in log and "AT+CREG?" in log and "PCM " in log and "4821" not in log + d.out, "the PIN is nowhere to be seen", log)
    ph.stop()

    # A wrong one costs exactly one try, however often the device starts.
    ph = Phone("pin-wrong", "--pin", "1111")
    c = conf(ph, pin=2222)
    for start in range(3):
        d = Device(c, IMAGE)
        if start == 0:
            d.wait(r"^\[module\] the SIM rejects the PIN, 2 tries left")
        else:
            d.wait(r"^\[module\] a wrong PIN was entered before, so the stored one is not sent by itself")
        d.wait(r"^\[module\] the SIM needs its PIN, 2 tries left")
        if start == 1:
            d.write("sim reboot\n")
            d.wait(r"^\[module\] the SIM needs its PIN, 2 tries left")
            d.cmd("module restart")
            d.wait(r"^\[module\] the SIM needs its PIN, 2 tries left")
        if start < 2:
            d.stop()
        check(wrong_pins(ph) == 1, f"one wrong try after start {start + 1}", wrong_pins(ph))
    # Typing: the last try needs a second thought.
    d.cmd("pin 3333")
    d.wait(r"^\[module\] the SIM needs its PIN, 1 tries left")
    d.cmd("pin 4444", "ERROR: only one try is left")
    check(wrong_pins(ph) == 2, "not sent")
    d.cmd("pin 1111 force")
    d.wait(r"^\[module\] ready")
    d.cmd("pin 1111", "ERROR: the SIM is not waiting")
    d.stop()
    ph.stop()

    # No tries left, no way to see them, and no SIM.
    ph = Phone("pin-puk", "--pin", "1111", "--pin-tries", 0)
    d = Device(conf(ph, pin=1111), IMAGE)
    d.wait(r"^\[module\] the SIM is locked and needs its PUK")
    d.cmd("pin 1111", "ERROR: the SIM is not waiting")
    d.stop()
    ph.stop()
    ph = Phone("pin-unknown", "--pin", "1111", "--no-spic")
    d = Device(conf(ph, pin=1111), IMAGE)
    d.wait(r"^\[module\] cannot see how many PIN tries are left, so the stored PIN is not sent by itself")
    d.cmd("pin 1111")
    d.wait(r"^\[module\] ready")
    check(wrong_pins(ph) == 0, "nothing wrong sent")
    d.stop()
    ph.stop()
    ph = Phone("no-sim", "--no-sim")
    d = Device(ph, IMAGE)
    d.wait(r"^\[module\] no usable SIM \(\+CME ERROR: SIM not inserted\)", 30)
    d.stop()
    ph.stop()


def test_module_settings():
    ph = Phone("settings", "--auto-answer", 0.1, "--silent-pcm")
    f = ph.dir / "module.conf"

    def refused(text, why):
        f.write_text(text)
        r = subprocess.run([str(DEVICE), "--fs", str(IMAGE), "--module", str(f)], capture_output=True, text=True, stdin=subprocess.DEVNULL)
        check(r.returncode == 1 and why in r.stderr and "98765" not in r.stderr, f"{text!r} refused", r.stderr)

    refused("pcm = /x\n", "need both 'at' and 'pcm'")
    refused("at = /x\npcm = /y\npni = 98765\n", "line 3: not understood")
    refused("at = /x\npcm = /y\npin 98765\n", "line 3: not understood")
    refused("at = /x\npcm = /y\npin = 98765a\n", "4 to 8 digits")

    # A module that sends no audio: paced by itself the call cannot go on, by the clock it can.
    d = Device(conf(ph), IMAGE)
    d.wait(r"^\[module\] ready")
    d.cmd("set repeats 1")
    d.cmd("call 1 2 2", "ERROR: give a phone number")
    d.cmd("call 1 2 2 +48123456789")
    d.wait(r"^\+CALL: ended, no audio from the module")
    d.cmd("set pace timer")
    d.cmd("call 1 2 2 +48123456789")
    d.wait(r"^\+CALL: ended, finished")
    want, got = message((1, 2, 2)), ph.heard()
    check(len(want) * 0.97 < len(got) < len(want) * 1.2, "about the whole message is heard", f"{len(got)} of {len(want)}")
    d.stop()
    ph.stop()

    # Firmware without audio over USB: said at the start, and the call ends cleanly.
    ph = Phone("no-usb-audio", "--auto-answer", 0.1, "--no-usb-audio")
    d = Device(conf(ph, audio_format=""), IMAGE)
    d.wait(r"^\[module\] this firmware does not know AT\+CPCMREG")
    d.wait(r"^\[module\] ready")
    d.cmd("call 1 2 2 +48123456789")
    d.wait(r"^\+CALL: ended, module refused audio")
    d.stop()
    r = subprocess.run([sys.executable, str(ROOT / "tools/module_check.py"), ph.ports[1], ph.ports[3]], capture_output=True, text=True)
    check("AT+CPCMREG  NOT supported" in r.stdout, "module-check sees it too", r.stdout + r.stderr)
    ph.stop()


def test_module_check():
    ph = Phone("check", "--pin", "1111")
    usb = ph.dir / "usb"                                    # a USB tree with the simulated ports in it
    for interface, port in (("1-2:1.2", ph.ports[1]), ("1-2:1.5", ph.ports[3])):
        (usb / interface / "tty").mkdir(parents=True)
        (usb / interface / "bInterfaceNumber").write_text(f"0{interface[-1]}\n")
    (usb / "1-2").mkdir()
    (usb / "1-2/idVendor").write_text("1e0e\n")
    (usb / "1-2/idProduct").write_text("9011\n")
    run = lambda *a: subprocess.run([sys.executable, str(ROOT / "tools/module_check.py"), *a], capture_output=True, text=True,
                                    env={**os.environ, "MODULE_CHECK_SYSFS": str(usb)})
    r = run()
    check(r.returncode == 1 and "USB device 1e0e:9011" in r.stdout and "modprobe option" in r.stdout, "a module without driver", r.stdout)
    r = run(ph.ports[1], ph.ports[3])
    for text in (f"{ph.ports[1]}: answers AT commands", f"{ph.ports[3]}: does not answer", "A7602E-H", "SIMULATED",
                 "SIM PIN; PIN tries left: 3", "AT+CPCMREG  supported: (0-1)", f"pcm = {ph.ports[3]}    <- candidate"):
        check(text in r.stdout, f"{text!r} in the report", r.stdout + r.stderr)
    check(wrong_pins(ph) == 0, "no PIN sent")
    (usb / "1-2/idVendor").write_text("1234\n")
    r = run()
    check(r.returncode == 1 and "No SIMCom module found" in r.stderr, "no module")
    ph.stop()


def test_uart_pty():
    ph = Phone("uart", "--auto-answer", 0.1)
    p = subprocess.Popen([str(DEVICE), "--fs", str(IMAGE), "--uart", "pty", *ph.ports], stdout=subprocess.PIPE, text=True)
    path = re.search(r"UART on (\S+)", p.stdout.readline())[1]
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    seen = b""

    def until(text):
        nonlocal seen
        end = time.monotonic() + 15
        while text not in seen:
            check(time.monotonic() < end, f"{text!r} not on the UART", repr(seen[-800:]))
            if select.select([fd], [], [], 0.05)[0]:
                seen += os.read(fd, 65536)
        seen = seen.split(text, 1)[1]

    until(b"[module] ready")
    os.write(fd, b"set repeats 1\rcall 1 1 2\r")
    until(b"+CALL: ended, finished")
    heard_exactly(ph, (1, 1, 2))
    os.write(fd, b"sim reboot\r")
    until(b"[boot] restarted")
    until(b"[module] ready")                                # same port after a reboot
    p.terminate()
    check(p.wait(5) == 0, "clean exit")
    os.close(fd)
    ph.stop()


if __name__ == "__main__":
    r = subprocess.run([sys.executable, str(ROOT / "tools/pack.py"), str(ROOT / "samples"), str(LIB)], capture_output=True, text=True)
    check(r.returncode == 0, "packing the sample clips", r.stdout + r.stderr)
    for f in (LIB / "audio").glob("*/*.ima"):
        PCM[f.parent.name, int(f.stem)] = decode(f.read_bytes()[64:])
    tests = {k[5:]: v for k, v in list(globals().items()) if k.startswith("test_")}
    if len(sys.argv) > 1:
        tests = {k: tests[k] for k in sys.argv[1:]}
    failed = 0
    with ThreadPoolExecutor(6) as ex:
        jobs = {k: ex.submit(v) for k, v in tests.items()}
        for k, f in jobs.items():
            try:
                f.result()
                print(f"ok {k.replace('_', ' ')}", flush=True)
            except BaseException as e:
                failed += 1
                print(f"FAIL {k}: {type(e).__name__}: {e}", flush=True)
    for p in started:                                       # left over from a failed test
        if p.poll() is None:
            p.kill()
    sys.exit(f"{failed} test(s) failed" if failed else print("all device tests passed"))
