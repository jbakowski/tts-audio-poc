# GSM voice message playback: Linux POC (littlefs)

Turns ordinary audio files into clip files, stores them in a littlefs partition on a simulated 64 MB NOR flash, and
plays one A + B + C message, either to a WAV file or into a simulated call. `src/` is portable C meant to move to the
STM32F446 firmware.

The `main` branch holds the earlier version, which stores all clips in one packed image without a filesystem.

## Run it

Needs gcc, make, ffmpeg and Python 3 with numpy and littlefs-python (`pip install numpy littlefs-python`).

    make message.wav                 # clips/ -> littlefs image -> flash -> message.wav
    make message.wav ID="3 1 2" -B   # another combination
    make listen                      # the same message limited to telephone bandwidth
    make test                        # all tests, about a minute

To try your own recordings, put them in `clips/` as `A_004_name.mp3`, `B_004_name.m4a` and so on. Any format ffmpeg
reads will work. The clips supplied are synthetic placeholders (`tools/make_samples.sh`).

## Working with the filesystem

    ./gsm_poc image flash.img library.lfs    # program a whole image, as in production
    ./gsm_poc sync  flash.img library        # send only new or changed clips, compared by CRC
    ./gsm_poc list  flash.img                # clips on the device and space used

`tools/pack.py` writes `library/audio/A/001.ima` and so on, and `library.lfs`, an image of that folder built with
`littlefs-python`. The image contains only the used blocks. littlefs erases the rest of the partition as it needs it.

| Setting | Value |
|---|---|
| Partition | `0x00100000` to `0x01000000` (15 MB), all reachable with 3-byte addresses |
| Block size | 4096 bytes |
| Longest file name | 31 |
| littlefs | v2.11.3 in `third_party/littlefs`, unmodified; on-disk format 2.1 |

These must match between `src/clip_store.h` and `tools/pack.py`. Both check the on-disk format.

## Simulated call

    python3 tools/fake_module.py --wav call.wav &
    ./gsm_poc stream flash.img 1 2 1 /tmp/gsm_at /tmp/gsm_pcm +48000000000

With a real module, replace the two ports with its AT and PCM serial ports (and the number with yours). Use native
Linux rather than WSL. Add `timer` at the end to pace by the PC clock instead of by incoming audio.

`fake_module.py` can run its clock fast or slow, hang up, and lose a byte; see `--help`. **Its timing and buffering
are assumptions, not measured A7602E-H behaviour.**

## Files

| Path | Purpose | Goes to firmware? |
|---|---|---|
| `src/clip_store.*` | Clips on littlefs: open, check, replace, remove | Yes |
| `src/player.*` | Flash read-ahead, A/B/C sequence, repeats, PCM ring | Yes |
| `src/audio_codec.*` | 20 ms codec interface; IMA ADPCM and raw PCM | Yes |
| `src/crc32.*` | CRC, same as zlib | Yes |
| `src/flash_if.h` | Four flash functions to implement on the target | Yes |
| `third_party/littlefs/` | The filesystem (BSD-3-Clause) | Yes |
| `host/` | Flash simulator and command-line program | No |
| `tools/pack.py` | Stand-in for the configuration app | No, but it shows what the app must do |
| `tests/` | Core and end-to-end tests | Core tests can join your Linux test build |

## Porting notes

- **`flash_read` must wait while the chip is busy, and must not return an error for it.** littlefs marks its cache as
  valid before it reads, so a retry after a failed read returns stale data. The player calls `flash_is_busy()` first and
  skips its turn instead of waiting. After a real read error it ends the message and does not retry. Mount again before
  using the store.
- Clips stay open while a message plays, and the store refuses all writes until `player_stop()`. An upload already in
  progress pauses and can continue afterwards. Firmware downloads use the same chip but not this store, so the firmware
  has to pause those itself.
- A failed mount never formats. `clip_store_format()` is for production or an explicit request.
- `player_start()` reads all three clips to check their CRCs, so call it while dialling. Call `player_stop()` after every
  message and on hang-up.
- Guard the clip store with a mutex. One upload step can hold it for about half a second on a nearly full partition,
  plus the time for any erase.
- `player_service()` is the decoder task's work and `player_pull()` the USB task's. The POC calls both from one thread.
  With two tasks, protect the ring counters with a critical section, or replace the ring with a FreeRTOS stream buffer.
- No heap is used (`LFS_NO_MALLOC`). Allocate `player_t` (11.8 kB) and `clip_store_t` (1.7 kB) statically. Those are
  64-bit PC sizes; they will be slightly smaller on the STM32.

## Not covered

- Real A7602E-H behaviour: PCM pacing, byte loss, zero-length packets, AT responses.
- The call's speech codec (AMR-NB or AMR-WB). `make listen` limits the bandwidth only.
- STM32 USB host driver, SPI driver, CPU load, stack use, code size on Cortex-M4.
- G.722. The codec interface has room for it. On the sample message, ffmpeg's G.722 had about 37 dB signal-to-noise
  ratio against 30 dB for IMA ADPCM.
- Loudness matching is one gain per clip, limited by its peak. There is no compressor or limiter.
