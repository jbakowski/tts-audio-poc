# GSM voice message playback: Linux POC

Turns ordinary audio files into a library image, stores it in a simulated 64 MB NOR flash, and plays one
A + B + C message from it, either to a WAV file or into a simulated call. `src/` is portable C meant to move to the
STM32F446 firmware.

## Run it

Needs gcc, make, ffmpeg and Python 3 with numpy.

    make message.wav                 # clips/ -> library -> flash -> message.wav
    make message.wav ID="3 1 2" -B   # another combination
    make listen                      # the same message limited to telephone bandwidth
    make test                        # all tests, under 2 minutes

To try your own recordings, put them in `clips/` as `A_004_name.mp3`, `B_004_name.m4a` and so on. Any format ffmpeg
reads will work. The clips supplied are synthetic placeholders (`tools/make_samples.sh`).

## Simulated call

    python3 tools/fake_module.py --wav call.wav &
    ./gsm_poc load flash.img library.bin
    ./gsm_poc stream flash.img 1 2 1 /tmp/gsm_at /tmp/gsm_pcm +48000000000

With a real module, replace the two ports with its AT and PCM serial ports (and the number with yours). Use native
Linux rather than WSL. Add `timer` at the end to pace by the PC clock instead of by incoming audio.

`fake_module.py` can run its clock fast or slow, hang up, and lose a byte; see `--help`. **Its timing and buffering
are assumptions, not measured A7602E-H behaviour.**

## Files

| Path | Purpose | Goes to firmware? |
|---|---|---|
| `src/audio_codec.*` | 20 ms codec interface; IMA ADPCM and raw PCM | Yes |
| `src/audio_lib.*` | Library format, slot selection, safe update | Yes |
| `src/player.*` | Flash read-ahead, A/B/C sequence, repeats, PCM ring | Yes |
| `src/crc32.*` | CRC, same as zlib | Yes |
| `src/flash_if.h` | Three flash functions to implement on the target | Yes |
| `host/` | Flash simulator and command-line program | No |
| `tools/pack.py` | Stand-in for the configuration app | No, but it shows what the app must do |
| `tests/` | Core and end-to-end tests | Core tests can join your Linux test build |

## Porting notes

- Implement `flash_read`, `flash_program` and `flash_erase_block`. Return `FLASH_BUSY` while the chip is erasing.
- `player_service()` is the decoder task's work and `player_pull()` the USB task's. The POC calls both from one thread.
  With two tasks, protect the ring counters with a critical section, or replace the ring with a FreeRTOS stream buffer.
- `player_start()` reads all three clips to check their CRCs, so call it while dialling, not after the call is answered.
- `player_t` is about 10.6 kB, buffers included. Allocate it statically.

## Not covered

- Real A7602E-H behaviour: PCM pacing, byte loss, zero-length packets, AT responses.
- The call's speech codec (AMR-NB or AMR-WB). `make listen` limits the bandwidth only.
- STM32 USB host driver, SPI driver, CPU load, stack use, code size on Cortex-M4.
- G.722. The codec interface has room for it. On the sample message, ffmpeg's G.722 had about 37 dB signal-to-noise
  ratio against 30 dB for IMA ADPCM.
- Loudness matching is one gain per clip, limited by its peak. There is no compressor or limiter.
