#!/usr/bin/env python3
"""Stand-in for the configuration app: turn ordinary audio files into a library image.

Clips are named <category>_<id>_<anything>.<ext>, e.g. B_002_building-two.mp3.
Any format ffmpeg can read is accepted.
"""
import argparse, re, struct, subprocess, sys, zlib
from pathlib import Path
import numpy as np

RATE, FRAME = 16000, 320
LIMIT_S = {"A": 4.0, "B": 4.0, "C": 20.0}
SPEECH_DBFS, PEAK_DBFS, GAP_MS = -20.0, -1.0, 200
CODECS = {"pcm": 0, "ima": 1}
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


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("clips", type=Path)
    ap.add_argument("output", type=Path)
    ap.add_argument("--codec", choices=CODECS, default="ima")
    ap.add_argument("--gap-ms", type=int, default=GAP_MS)
    a = ap.parse_args()

    entries, audio, seen, failed = [], bytearray(), {}, 0
    print(f"{'clip':34} {'level':>7} {'gain':>7} {'length':>8}")
    for path in sorted(p for p in a.clips.iterdir() if p.is_file() and not p.name.startswith(".")):
        try:
            m = re.match(r"([ABC])_(\d+)(?:_.*)?\.\w+$", path.name)
            if not m or int(m[2]) > 65535:
                raise ClipError("name must look like A_001_name.mp3")
            key = (m[1], int(m[2]))
            if key in seen:
                raise ClipError(f"same category and number as {seen[key]}")
            pcm, level, gain = prepare(load(path), LIMIT_S[key[0]])
            data = ima_encode(pcm) if a.codec == "ima" else pcm.astype("<i2").tobytes()
        except ClipError as e:
            print(f"{path.name:34} REJECTED: {e}")
            failed += 1
            continue
        seen[key] = path.name
        entries.append(struct.pack("<BBHIHHI", ord(key[0]), 0, key[1], len(audio), len(pcm) // FRAME, a.gap_ms,
                                   zlib.crc32(data)))
        audio += data
        print(f"{path.name:34} {level:7.1f} {gain:+7.1f} {len(pcm) / RATE:6.2f} s")
    if failed or not entries:
        sys.exit(f"{failed} file(s) rejected, no library written" if failed else "no clips found")

    payload = b"".join(entries) + bytes(audio)
    hdr = struct.pack("<IHBBIIII", 0x424C4147, 1, CODECS[a.codec], 0, 0, len(entries), 28 + len(payload),
                      zlib.crc32(payload))
    a.output.write_bytes(hdr + struct.pack("<I", zlib.crc32(hdr)) + payload)
    print(f"\n{a.output}: {len(entries)} clips, {28 + len(payload):,} bytes, codec {a.codec}")


if __name__ == "__main__":
    main()
