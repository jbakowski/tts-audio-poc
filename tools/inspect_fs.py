#!/usr/bin/env python3
"""Show a littlefs image as the device will see it and check it, before it is combined with the application.

Takes an image from tools/pack.py, a partition saved with "sim save", or a dump of the whole 64 MB flash
chip. Never changes the file. Ends with an error if anything in the image is wrong, so a build script can
use it as a check.
"""
import argparse, re, signal, struct, sys, wave, zlib
from pathlib import Path
from littlefs import LittleFS, LittleFSError, UserContext
import messages, pack

FLASH_SIZE, PART_ADDR = 64 << 20, 1 << 20                       # as in src/flash_if.h and src/clip_store.h
PART_SIZE = pack.BLOCK_SIZE * pack.BLOCK_COUNT
MANIFEST = "/audio/manifest.bin"
HEADER = struct.Struct(f"<IBBHI{pack.LABEL_SIZE}sI")
FRAME_BYTES = {0: 2 * pack.FRAME, 1: pack.FRAME // 2}           # by codec


def mount(path):
    data = path.read_bytes()
    if len(data) == FLASH_SIZE:
        data = data[PART_ADDR:PART_ADDR + PART_SIZE]
    if not data or len(data) > PART_SIZE:
        sys.exit(f"{path}: {len(data):,} bytes is neither a partition (up to 15 MB) nor a 64 MB flash dump")
    context = UserContext(PART_SIZE)                            # a copy in memory
    context.buffer[:] = data.ljust(PART_SIZE, b"\xff")
    try:                                                        # mount=True would format what it cannot mount
        fs = LittleFS(context, mount=False, block_size=pack.BLOCK_SIZE, block_count=pack.BLOCK_COUNT, name_max=pack.NAME_MAX)
        fs.mount()
        return fs
    except LittleFSError as e:
        sys.exit(f"{path}: littlefs does not mount ({e})")


def read(fs, path):
    with fs.open(path, "rb") as f:
        return f.read()


def clip_path(category, number):
    return f"/audio/{category}/{number:03}.ima"


def check_clip(data):
    """Returns (problem or None, codec, frames, crc, label)."""
    if len(data) < HEADER.size:
        return "too short", None, 0, None, ""
    magic, version, codec, _, frames, label, crc = HEADER.unpack_from(data)
    label = label.split(b"\0")[0].decode(errors="replace")
    if magic != 0x50494C43 or version != 2 or codec not in FRAME_BYTES:
        return "not a clip of this version", None, 0, None, ""
    if len(data) != HEADER.size + frames * FRAME_BYTES[codec]:
        return "wrong size", codec, frames, crc, label
    if zlib.crc32(data[HEADER.size:], zlib.crc32(data[:HEADER.size - 4])) != crc:
        return "DAMAGED", codec, frames, crc, label
    return None, codec, frames, crc, label


def read_manifest(data):
    """Returns ({(category, number): (size, crc)}, set number), or raises ValueError."""
    if len(data) < 12:
        raise ValueError("too short")
    magic, version, _, count, crc = struct.unpack_from("<IBBHI", data)
    if magic != 0x4E414D43 or version != 1 or len(data) != 12 + 12 * count:
        raise ValueError("not a manifest of this version, or wrong size")
    if zlib.crc32(data[12:], zlib.crc32(data[:8])) != crc:
        raise ValueError("CRC is wrong")
    rows = list(struct.iter_unpack("<BBHII", data[12:]))
    keys = [(c, n) for c, _, n, _, _ in rows]
    if keys != sorted(set(keys)) or any(c >= len(messages.CATEGORIES) for c, _ in keys):
        raise ValueError("entries are out of order")
    return {(messages.CATEGORIES[c], n): (size, crc_) for c, _, n, size, crc_ in rows}, crc


def decode(data, codec):
    if codec == 0:
        return data
    pred = idx = 0
    out = []
    for byte in data:
        for n in (byte & 15, byte >> 4):
            d = ((2 * (n & 7) + 1) * pack.STEP[idx]) >> 3
            pred = max(-32768, min(32767, pred - d if n & 8 else pred + d))
            idx = max(0, min(88, idx + pack.INDEX[n & 7]))
            out.append(pred)
    return struct.pack(f"<{len(out)}h", *out)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("image", type=Path, nargs="?", default=Path("library.lfs"))
    ap.add_argument("--wav", type=Path, metavar="FOLDER", help="also decode every clip to a WAV file")
    a = ap.parse_args()
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)               # quiet when piped into head
    if not a.image.is_file():
        sys.exit(f"no file {a.image}")
    fs = mount(a.image)

    info, used = fs.fs_stat(), fs.used_block_count
    print(f"{a.image}: littlefs {info.disk_version >> 16}.{info.disk_version & 0xffff}, {used} of {info.block_count} blocks "
          f"of {info.block_size} bytes used ({100 * used / info.block_count:.0f}%)")

    problems, manifest, number = [], None, None
    try:
        manifest, number = read_manifest(read(fs, MANIFEST))
    except FileNotFoundError:
        problems.append(f"{MANIFEST}: missing")
    except ValueError as e:
        problems.append(f"{MANIFEST}: {e}")

    seen, totals = set(), {"folders": 0, "files": 0, "bytes": 0}

    def describe(path, data):
        """What stands behind a file name."""
        if path == MANIFEST:
            return f"set {number:08x}, {len(manifest)} clips" if manifest is not None else "NOT OK"
        m = re.fullmatch(r"/audio/(\w+)/(\d+)\.ima", path)
        if not m or m[1] not in messages.CATEGORIES or path != clip_path(m[1], int(m[2])):
            return "not one of ours"
        key = m[1], int(m[2])
        seen.add(key)
        problem, codec, frames, crc, label = check_clip(data)
        if not problem and manifest is not None and manifest.get(key) != (len(data), crc):
            problem = "other version" if key in manifest else "not in the set"
        if problem:
            problems.append(f"{path}: {problem}")
        if a.wav and codec is not None:
            a.wav.mkdir(parents=True, exist_ok=True)
            with wave.open(str(a.wav / f"{key[0]}_{key[1]:03}.wav"), "wb") as w:
                w.setnchannels(1); w.setsampwidth(2); w.setframerate(pack.RATE)
                w.writeframes(decode(data[HEADER.size:], codec))
        if codec is None:
            return problem
        return f"{problem or 'ok'}, {frames / 50:.2f} s, crc {crc:08x}, \"{label}\""

    def tree(folder, depth):
        for e in fs.scandir(folder or "/"):                     # the order in which the device lists them
            path, indent = f"{folder}/{e.name}", "  " * depth
            if e.type == 2:                                     # LFS_TYPE_DIR
                totals["folders"] += 1
                print(f"{indent}{e.name}/")
                tree(path, depth + 1)
            else:
                data = read(fs, path)
                totals["files"] += 1
                totals["bytes"] += len(data)
                print(f"{indent}{e.name:{28 - len(indent)}} {len(data):8}  {describe(path, data)}")

    print("\n/")
    tree("", 1)
    print("{folders} folders, {files} files, {bytes} bytes".format(**totals))
    for key in (manifest or {}):
        if key not in seen:
            problems.append(f"{clip_path(*key)}: missing")

    print()
    if problems:
        sys.exit("\n".join(["NOT OK:"] + [f"  {p}" for p in problems]))
    print(f"ok, {len(seen)} clips" + (f", written to {a.wav}/" if a.wav else ""))


if __name__ == "__main__":
    main()
