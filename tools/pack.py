#!/usr/bin/env python3
"""Stand-in for the configuration app: turn ordinary audio files into clip files and a littlefs image.

Source files are named area_001_anything.mp3, zone_002_anything.wav, alarm_003_anything.opus. Any format
ffmpeg can read is accepted. OUTPUT/audio/area/001.ima and so on are the clip files, and OUTPUT.lfs is a
littlefs image of them for production or first-time programming. The text shown in the simulator comes from
messages.toml, or else from the file name.
"""
import argparse, shutil, struct, subprocess, sys, zlib
from pathlib import Path
import numpy as np
import messages

RATE, FRAME = 16000, 320
LABEL_SIZE = 48
SPEECH_DBFS, PEAK_DBFS, GAP_MS = -20.0, -1.0, 200
CODECS = {"pcm": 0, "ima": 1}
# The partition, as in src/clip_store.h. Block size, name length and on-disk format must match.
BLOCK_SIZE, BLOCK_COUNT, NAME_MAX, DISK_VERSION = 4096, 15 * 256, 31, (2, 1)
STEP = [7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80,
        88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598,
        658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
        3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289,
        16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767]
INDEX = [-1, -1, -1, -1, 2, 4, 6, 8]


class ClipError(Exception):
    pass


def db(x):
    return 20 * np.log10(max(float(x), 1e-9))


def load(path):
    r = subprocess.run(["ffmpeg", "-v", "error", "-i", str(path), "-map", "0:a:0", "-ac", "1", "-ar", str(RATE),
                        "-f", "s16le", "-"], capture_output=True)
    if r.returncode or len(r.stdout) < 2 * FRAME:
        raise ClipError("not a readable audio file")
    return np.frombuffer(r.stdout, "<i2").astype(np.float64) / 32768


def prepare(x, limit_s):
    """Trim silence, then match the level of the speech itself (pauses ignored)."""
    n = len(x) // 160
    rms = np.sqrt(np.mean(x[:n * 160].reshape(n, 160) ** 2, axis=1))          # 10 ms windows
    if rms.max() < 10 ** (-55 / 20):
        raise ClipError("no speech found (silent file)")
    idx = np.flatnonzero(rms > rms.max() * 10 ** (-35 / 20))
    start, end = max(0, idx[0] - 3) * 160, min(n, idx[-1] + 6) * 160          # keep 30 ms / 50 ms
    speech = rms[rms > rms.max() * 10 ** (-20 / 20)]
    level = db(np.sqrt(np.mean(speech ** 2)))
    x = x[start:end]
    if len(x) / RATE > limit_s:
        raise ClipError(f"{len(x) / RATE:.1f} s long, the limit is {limit_s:.0f} s")
    gain = min(SPEECH_DBFS - level, PEAK_DBFS - db(np.abs(x).max()))
    x = x * 10 ** (gain / 20)
    x = np.concatenate([x, np.zeros(-len(x) % FRAME)])
    return np.round(x * 32767).astype(np.int16), level, gain


def ima_encode(pcm):
    pred = idx = 0
    out = bytearray()
    for i, s in enumerate(pcm.tolist()):
        step, d = STEP[idx], s - pred
        sign, mag = (8 if d < 0 else 0), min(7, (abs(d) << 2) // STEP[idx])
        diff = ((2 * mag + 1) * step) >> 3                                    # same rounding as the decoder
        pred = max(-32768, min(32767, pred - diff if sign else pred + diff))
        idx = max(0, min(88, idx + INDEX[mag]))
        if i & 1:
            out[-1] |= (sign | mag) << 4                                      # low nibble first
        else:
            out.append(sign | mag)
    return bytes(out)


def clip_file(data, codec, frames, gap_ms, label):
    text = label.encode()[:LABEL_SIZE - 1].decode(errors="ignore").encode()    # never cut a character in half
    head = struct.pack(f"<IBBHI{LABEL_SIZE}s", 0x50494C43, 2, codec, gap_ms, frames, text)
    return head + struct.pack("<I", zlib.crc32(data, zlib.crc32(head))) + data


def write_manifest(root):
    """Lists every clip file with its size and CRC, as in src/clip_set.h. Returns the number of the set."""
    entries = []
    for category, name in enumerate(messages.CATEGORIES):
        for f in (root / "audio" / name).glob("*.ima"):
            entries.append((category, int(f.stem), f.stat().st_size, struct.unpack("<I", f.read_bytes()[60:64])[0]))
    body = b"".join(struct.pack("<BBHII", c, 0, n, size, crc) for c, n, size, crc in sorted(entries))
    head = struct.pack("<IBBH", 0x4E414D43, 1, 0, len(entries))
    crc = zlib.crc32(body, zlib.crc32(head))
    (root / "audio/manifest.bin").write_bytes(head + struct.pack("<I", crc) + body)
    return crc


def build_image(root, image):
    """littlefs-python's own command, so any machine with the package can do this step."""
    from littlefs import lfs
    if tuple(lfs.__LFS_DISK_VERSION__) != DISK_VERSION:
        sys.exit(f"littlefs-python writes on-disk format {lfs.__LFS_DISK_VERSION__}, the firmware expects {DISK_VERSION}")
    subprocess.run([sys.executable, "-m", "littlefs", "create", str(root), str(image), "--block-size", str(BLOCK_SIZE),
                    "--block-count", str(BLOCK_COUNT), "--name-max", str(NAME_MAX), "--compact", "--no-pad"],
                   check=True, stdout=subprocess.DEVNULL)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("clips", type=Path)
    ap.add_argument("output", type=Path)
    ap.add_argument("--codec", choices=CODECS, default="ima")
    ap.add_argument("--messages", type=Path, default=Path("messages.toml"))
    ap.add_argument("--gap-ms", type=int, default=GAP_MS)
    a = ap.parse_args()

    try:
        texts = messages.load(a.messages)[0] if a.messages.exists() else {}
    except messages.MessagesError as e:
        sys.exit(str(e))
    if not a.clips.is_dir():
        sys.exit(f"no folder {a.clips}")

    files, seen, failed = {}, {}, 0
    print(f"from {a.clips}/")
    print(f"{'clip':44} {'level':>7} {'gain':>7} {'length':>8}")
    for path in sorted(p for p in a.clips.iterdir() if p.is_file() and not p.name.startswith(".")):
        try:
            parsed = messages.parse_name(path.name)
            if not parsed:
                raise ClipError("name must look like area_001_name.mp3, zone_... or alarm_...")
            key = parsed[:2]
            if key in seen:
                raise ClipError(f"same category and number as {seen[key]}")
            pcm, level, gain = prepare(load(path), messages.LIMIT_S[key[0]])
            data = ima_encode(pcm) if a.codec == "ima" else pcm.astype("<i2").tobytes()
        except ClipError as e:
            print(f"{path.name:44} REJECTED: {e}")
            failed += 1
            continue
        seen[key] = path.name
        files[f"audio/{key[0]}/{key[1]:03}.ima"] = clip_file(data, CODECS[a.codec], len(pcm) // FRAME, a.gap_ms,
                                                             texts.get(key, parsed[2]))
        print(f"{path.name:44} {level:7.1f} {gain:+7.1f} {len(pcm) / RATE:6.2f} s")
    if failed or not files:
        sys.exit(f"{failed} file(s) rejected, nothing written" if failed else "no clips found")

    if (a.output / "audio").is_dir():
        shutil.rmtree(a.output / "audio")                                     # only ever our own output
    for name, data in files.items():
        (a.output / name).parent.mkdir(parents=True, exist_ok=True)
        (a.output / name).write_bytes(data)
    set_id = write_manifest(a.output)
    image = a.output.with_suffix(".lfs")
    build_image(a.output, image)
    print(f"\n{image}: {len(files)} clips, {image.stat().st_size:,} bytes, codec {a.codec}, set {set_id:08x}")


if __name__ == "__main__":
    main()
