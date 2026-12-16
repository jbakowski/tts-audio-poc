#!/usr/bin/env python3
"""End-to-end tests: real files -> packer -> littlefs image -> C player -> WAV file."""
import os, struct, subprocess, sys, tempfile, wave
from pathlib import Path
import numpy as np

ROOT = Path(__file__).resolve().parent.parent
POC, PACK = ROOT / "gsm_poc", ROOT / "tools/pack.py"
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
    for f in sorted((root / "audio").glob("*/*.ima")):
        data = f.read_bytes()
        magic, ver, codec, gap, frames, label, crc = struct.unpack("<IBBHI48sI", data[:64])
        assert len(data) == 64 + frames * 160
        yield f.parent.name, int(f.stem), data[64:]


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
r = run(sys.executable, PACK, ROOT / "samples", lib)
check(r.returncode == 0, "MP3, Opus, WAV and M4A files convert")
img.write_bytes(os.urandom(64 << 20))                       # a used chip, not a blank one
r = run(POC, "image", img, lfs_img)
check(r.returncode == 0, "image built by littlefs-python mounts in the C library", r.stdout.strip())
parts = {(c, i): ffmpeg_decode(d) for c, i, d in clip_files(lib) if len(d) < 60000}      # WAV block limit
long_clip = next(d for c, i, d in clip_files(lib) if (c, i) == ("alarm", 3))
run(POC, "play", img, 1, 1, 3, T / "long.wav")                                          # ends with alarm 3
levels = [speech_level(p) for p in (*parts.values(), wav(T / "long.wav")[-4 * len(long_clip):])]
check(max(levels) - min(levels) < 1.5, "clips are level-matched", f"{min(levels):.1f} to {max(levels):.1f} dBFS")

sil = lambda ms: bytes(ms * 32)
once = parts["area", 1] + sil(200) + parts["zone", 3] + sil(200) + parts["alarm", 2]
expected = sil(1000) + once + sil(1500) + once
run(POC, "play", img, 1, 3, 2, T / "short.wav")
check(wav(T / "short.wav") == expected, "whole message matches ffmpeg's decoder bit for bit")

# 2. Changing single clips, and reading the result back with the Python tool
r = run(POC, "sync", img, lib)
check("0 clip(s) sent, 9 unchanged" in r.stdout, "nothing is sent when nothing changed")
changed = T / "changed"
changed.mkdir()
for f in (ROOT / "samples").iterdir():
    if f.name.startswith("zone_003"):
        (changed / "zone_003_other.opus").write_bytes((ROOT / "samples/area_002_north-warehouse.opus").read_bytes())
    else:
        (changed / f.name).write_bytes(f.read_bytes())
run(sys.executable, PACK, changed, T / "lib2")
r = run(POC, "sync", img, T / "lib2")
check("sent zone 3" in r.stdout and "1 clip(s) sent, 8 unchanged" in r.stdout, "only the changed clip is sent")
run(POC, "play", img, 1, 3, 2, T / "new.wav")
once2 = parts["area", 1] + sil(200) + parts["area", 2] + sil(200) + parts["alarm", 2]
check(wav(T / "new.wav") == sil(1000) + once2 + sil(1500) + once2, "the new clip plays, the others are untouched")
part = T / "partition.lfs"
part.write_bytes(img.read_bytes()[1 << 20:16 << 20])
r = run(sys.executable, "-m", "littlefs", "extract", part, T / "out", "--block-size", 4096, "--name-max", 31)
same = {f.relative_to(T / "lib2"): f.read_bytes() for f in (T / "lib2/audio").rglob("*.ima")}
back = {f.relative_to(T / "out"): f.read_bytes() for f in (T / "out/audio").rglob("*.ima")}
check(r.returncode == 0 and same == back, "littlefs-python reads back what the C library wrote")
run(POC, "sync", img, lib)

# 3. Looking inside an image
def inspect(image, *args):
    before = image.read_bytes()
    r = run(sys.executable, ROOT / "tools/inspect_fs.py", image, *args)
    if "Traceback" in r.stderr or image.read_bytes() != before:
        check(False, "inspecting never fails or changes the file", r.stderr)
    return r


r = inspect(lfs_img, "--wav", T / "wavs")
check(r.returncode == 0 and "Building complex number four" in r.stdout and "ok, 9 clips" in r.stdout, "a good image passes")
names = lambda text: [line.split()[:2] for line in text.split("\n/\n")[1].splitlines() if line.startswith(" ")]
tree = subprocess.run([ROOT / "gsm_device", "--fs", lfs_img, "--at", "/none"], input="sim wait\ntree\n", capture_output=True, text=True).stdout
check([n[0] for n in names(r.stdout)] == [n[0] for n in names(tree)] and len(names(tree)) == 14, "it shows the same tree as the device")
check(all(wav(T / f"wavs/{c}_{i:03}.wav") == pcm for (c, i), pcm in parts.items()), "its clips can be exported as WAV")
check(inspect(img).returncode == 0 and inspect(part).returncode == 0, "flash dumps and saved partitions open too")
good = lfs_img.read_bytes()
broken = T / "broken.lfs"
sample = (lib / "audio/alarm/003.ima").read_bytes()[20000:20064]
at = good.index(sample)
broken.write_bytes(good[:at] + bytes([good[at] ^ 1]) + good[at + 1:])
r = inspect(broken)
check(r.returncode == 1 and "/audio/alarm/003.ima: DAMAGED" in r.stderr, "one wrong bit is found")
tree = T / "wrong-set"
for f in (lib / "audio").rglob("*.*"):
    (tree / f.relative_to(lib)).parent.mkdir(parents=True, exist_ok=True)
    (tree / f.relative_to(lib)).write_bytes(f.read_bytes())
(tree / "audio/area/001.ima").unlink()
(tree / "audio/area/007.ima").write_bytes((lib / "audio/area/002.ima").read_bytes())
(tree / "audio/zone/001.ima").write_bytes((lib / "audio/zone/002.ima").read_bytes())
run(sys.executable, "-m", "littlefs", "create", tree, broken, "--block-size", 4096, "--block-count", 3840, "--name-max", 31, "--compact", "--no-pad")
r = inspect(broken)
check(r.returncode == 1 and all(t in r.stderr for t in ("area/001.ima: missing", "area/007.ima: not in the set", "zone/001.ima: other version")),
      "clips that do not match the manifest are named")
broken.write_bytes(os.urandom(200000))
r = inspect(broken)
check(r.returncode == 1 and "does not mount" in r.stderr, "junk is reported, not shown as an empty filesystem")

# 4. Files users will get wrong
bad = T / "bad"
bad.mkdir()
(bad / "area_001_text.mp3").write_text("not audio")
run("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "anullsrc=r=16000", "-t", "2", bad / "area_002_silent.wav")
run("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "sine=440:d=9", bad / "zone_001_long.wav")
run("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "sine=440:d=1", bad / "hello.wav")
r = run(sys.executable, PACK, bad, T / "bad-out")
check(r.returncode != 0 and r.stdout.count("REJECTED") == 4 and not (T / "bad-out.lfs").exists(),
      "damaged, silent, too long and misnamed files are rejected")


print("all end-to-end tests passed")
