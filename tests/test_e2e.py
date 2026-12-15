#!/usr/bin/env python3
"""End-to-end tests: real files -> packer -> littlefs image -> C player -> simulated call."""
import os, re, struct, subprocess, sys, tempfile, wave
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import numpy as np

ROOT = Path(__file__).resolve().parent.parent
POC, PACK, MODULE = ROOT / "gsm_poc", ROOT / "tools/pack.py", ROOT / "tools/fake_module.py"
tmp_dir = tempfile.TemporaryDirectory()
T = Path(tmp_dir.name)


def run(*cmd):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True, timeout=180)


def check(ok, name, detail=""):
    print(("ok " if ok else "FAIL ") + name + (f" ({detail})" if detail else ""))
    if not ok:
        sys.exit(1)


def wav(path):
    with wave.open(str(path)) as w:
        return w.readframes(w.getnframes())


def clip_files(root):
    """Category, number and audio of every clip file the packer wrote."""
    for f in sorted((root / "audio").glob("[ABC]/*.ima")):
        data = f.read_bytes()
        magic, ver, codec, gap, frames, crc = struct.unpack("<IBBHII", data[:16])
        assert len(data) == 16 + frames * 160
        yield f.parent.name, int(f.stem), data[16:]


def ffmpeg_decode(data):
    """Decode a clip with ffmpeg instead of our code, as a WAV file with one large ADPCM block."""
    align = 4 + len(data)
    fmt = struct.pack("<HHIIHHHH", 0x11, 1, 16000, 8000, align, 4, 2, min(65535, 1 + 2 * len(data)))
    body = bytes(4) + data
    f = T / "one.wav"
    f.write_bytes(b"RIFF" + struct.pack("<I", 4 + 8 + len(fmt) + 8 + len(body)) + b"WAVEfmt " +
                  struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(body)) + body)
    r = subprocess.run(["ffmpeg", "-v", "error", "-i", str(f), "-f", "s16le", "-"], capture_output=True)
    return r.stdout[2:]


def speech_level(pcm):
    x = np.frombuffer(pcm, "<i2").astype(float) / 32768
    r = np.sqrt(np.mean(x[:len(x) // 160 * 160].reshape(-1, 160) ** 2, axis=1))
    r = r[r > r.max() / 10]
    return 20 * np.log10(np.sqrt(np.mean(r ** 2)))


# 1. Converter, littlefs image and decoder
lib, lfs_img, img = T / "library", T / "library.lfs", T / "flash.img"
r = run(sys.executable, PACK, ROOT / "clips", lib)
check(r.returncode == 0, "MP3, Opus, WAV and M4A files convert")
img.write_bytes(os.urandom(64 << 20))                       # a used chip, not a blank one
r = run(POC, "image", img, lfs_img)
check(r.returncode == 0, "image built by littlefs-python mounts in the C library", r.stdout.strip())
parts = {(c, i): ffmpeg_decode(d) for c, i, d in clip_files(lib) if len(d) < 60000}      # WAV block limit
long_clip = next(d for c, i, d in clip_files(lib) if (c, i) == ("C", 1))
run(POC, "play", img, 1, 1, 1, T / "long.wav")                                          # ends with C 1
levels = [speech_level(p) for p in (*parts.values(), wav(T / "long.wav")[-4 * len(long_clip):])]
check(max(levels) - min(levels) < 1.5, "clips are level-matched", f"{min(levels):.1f} to {max(levels):.1f} dBFS")

sil = lambda ms: bytes(ms * 32)
once = parts["A", 1] + sil(200) + parts["B", 3] + sil(200) + parts["C", 2]
expected = sil(1000) + once + sil(1500) + once
run(POC, "play", img, 1, 3, 2, T / "short.wav")
check(wav(T / "short.wav") == expected, "whole message matches ffmpeg's decoder bit for bit")

# 2. Changing single clips, and reading the result back with the Python tool
r = run(POC, "sync", img, lib)
check("0 clip(s) sent, 8 unchanged" in r.stdout, "nothing is sent when nothing changed")
changed = T / "changed"
changed.mkdir()
for f in (ROOT / "clips").iterdir():
    if f.name.startswith("B_003"):
        (changed / "B_003_other.opus").write_bytes((ROOT / "clips/A_002_test-message.opus").read_bytes())
    else:
        (changed / f.name).write_bytes(f.read_bytes())
run(sys.executable, PACK, changed, T / "lib2")
r = run(POC, "sync", img, T / "lib2")
check("sent B 3" in r.stdout and "1 clip(s) sent, 7 unchanged" in r.stdout, "only the changed clip is sent")
run(POC, "play", img, 1, 3, 2, T / "new.wav")
once2 = parts["A", 1] + sil(200) + parts["A", 2] + sil(200) + parts["C", 2]
check(wav(T / "new.wav") == sil(1000) + once2 + sil(1500) + once2, "the new clip plays, the others are untouched")
part = T / "partition.lfs"
part.write_bytes(img.read_bytes()[1 << 20:16 << 20])
r = run("littlefs-python", "extract", part, T / "out", "--block-size", 4096, "--name-max", 31)
same = {f.relative_to(T / "lib2"): f.read_bytes() for f in (T / "lib2/audio").rglob("*.ima")}
back = {f.relative_to(T / "out"): f.read_bytes() for f in (T / "out/audio").rglob("*.ima")}
check(r.returncode == 0 and same == back, "littlefs-python reads back what the C library wrote")
run(POC, "sync", img, lib)

# 3. Files users will get wrong
bad = T / "bad"
bad.mkdir()
(bad / "A_001_text.mp3").write_text("not audio")
run("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "anullsrc=r=16000", "-t", "2", bad / "A_002_silent.wav")
run("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "sine=440:d=9", bad / "B_001_long.wav")
run("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "sine=440:d=1", bad / "hello.wav")
r = run(sys.executable, PACK, bad, T / "bad-out")
check(r.returncode != 0 and r.stdout.count("REJECTED") == 4 and not (T / "bad-out.lfs").exists(),
      "damaged, silent, too long and misnamed files are rejected")


# 4. Simulated calls, in parallel
def call(name, pace, *module_args):
    at, pcm, out = T / f"{name}.at", T / f"{name}.pcm", T / f"{name}.wav"
    m = subprocess.Popen([sys.executable, str(MODULE), "--at", str(at), "--pcm", str(pcm), "--wav", str(out),
                          *map(str, module_args)], stdout=subprocess.PIPE, text=True)
    m.stdout.readline()
    s = run(POC, "stream", img, 1, 3, 2, at, pcm, "+48000000000", pace)
    log = m.communicate(timeout=30)[0]
    bad = [int(x) for x in re.search(r"underruns (\d+), overflow bytes (\d+)", log).groups()]
    return s.stdout, bad, wav(out)


jobs = {"normal": ("rx",), "fast": ("rx", "--clock-percent", 5), "slow": ("rx", "--clock-percent", -5),
        "timer_fast": ("timer", "--clock-percent", 5), "timer_slow": ("timer", "--clock-percent", -5),
        "hangup": ("rx", "--hangup-after", 3), "lost": ("rx", "--drop-byte-at", 60001)}
with ThreadPoolExecutor(len(jobs)) as ex:
    res = {k: f.result() for k, f in {k: ex.submit(call, k, *v) for k, v in jobs.items()}.items()}

for k, label in (("normal", "nominal clock"), ("fast", "module clock 5% fast"), ("slow", "module clock 5% slow")):
    out, bad_, heard = res[k]
    check(bad_ == [0, 0] and heard[:len(expected)] == expected, f"paced by incoming audio, {label}: call is bit-exact")
check(res["timer_fast"][1][0] > 0, "paced by a timer, module 5% fast: dropouts, as expected",
      f"{res['timer_fast'][1][0]} underruns")
check(res["timer_slow"][1][1] > 0, "paced by a timer, module 5% slow: audio lost, as expected",
      f"{res['timer_slow'][1][1]} bytes")
check("remote hung up" in res["hangup"][0], "hang-up during playback ends the stream cleanly")
heard = np.frombuffer(res["lost"][2][60800:len(expected) - 1280], "<i2").astype(float)
want = np.frombuffer(expected[60800:len(expected) - 1280], "<i2").astype(float)
heard = heard[:len(want)]
err = np.sqrt(np.mean((heard - want[:len(heard)]) ** 2)) / np.sqrt(np.mean(want ** 2))
check(err > 1, "one lost byte ruins everything after it, as expected", f"error {err:.0f}x the signal")
print("all end-to-end tests passed")
