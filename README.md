# GSM voice message playback: simulator and POC

A simulated device that stores voice clips in littlefs and calls you to play one A + B + C message. The device is one C
process running FreeRTOS tasks, with a UART command line. The cellular module and the phone at the other end are a
separate process, so you can answer, listen and hang up.

Branches: `main` has the first POC with a packed clip library, `littlefs` the storage work, `simulator` this version.

## Start

Needs gcc, make, ffmpeg and Python 3 with numpy and littlefs-python. tmux is optional.

    # Arch
    sudo pacman -S --needed base-devel ffmpeg tmux python-pip python-numpy
    pip install --user --break-system-packages littlefs-python

    # Debian, Ubuntu
    sudo apt install gcc make ffmpeg tmux python3-pip python3-numpy
    pip install --user --break-system-packages littlefs-python

    make sim

littlefs-python is not packaged by the distributions. `--break-system-packages` only lifts pip's guard against
installing next to system packages; with `--user` it goes to `~/.local`, and it has no dependencies of its own. A
virtual environment works too.

`make sim` builds everything, makes a littlefs image from `clips/` and opens the device and the phone side by side.
Without tmux, use two terminals: `tools/phone.py` and `./gsm_device --fs library.lfs`.

    gsm:/> call 1 2 1          the phone rings: press a in its window to answer, d to decline, h to hang up
    gsm:/> status              works during a call, like every other command
    gsm:/> hangup

Calls play on your speakers through pacat, aplay or ffplay, whichever works, and are saved in `calls/`.

## UART commands

| Command | Purpose |
|---|---|
| `call A B C [number]`, `hangup`, `status` | Calls |
| `set repeats N`, `set lead-in MS`, `set repeat-gap MS` | How messages are played |
| `list`, `rm A 4` | Voice clips; `list` checks every CRC |
| `ls`, `cd`, `pwd`, `tree`, `df` | Walk the filesystem |
| `info A 1`, `info FILE`, `hexdump FILE [offset] [length]` | Look inside files |
| `stats` | Tasks, flash operations, heap |
| `sim help` | Simulator-only tricks, below |

| Simulator only | Effect |
|---|---|
| `sim flash-busy 500` | Flash cannot be read for 500 ms, as during an erase |
| `sim timing typical\|worst\|off` | Flash speed, from the MX25L51273G datasheet |
| `sim corrupt B 2` | Flips one bit in a clip |
| `sim sync FOLDER` | Uploads new or changed clips in the background, e.g. `sim sync library` |
| `sim power-cut [N]` | Cuts the power now, or during flash write N from now |
| `sim reboot` | Restarts the program; only the flash keeps its contents |
| `sim save FILE` | Saves the partition; open it with `littlefs-python extract` |

Every command ends with `OK` or `ERROR: reason`. Lines starting with `+` or `[` come from other tasks at any time.
There is history (arrow up), and Ctrl-D stops the simulator.

**Use another terminal program:** `./gsm_device --fs library.lfs --uart pty` prints a port for `picocom`, or for your
own scripts.

**Run a script:** `printf 'sim wait\ncall 1 2 1\nsim wait\n' | ./gsm_device --fs library.lfs`, with
`tools/phone.py --auto-answer 1` running.

**Your own clips:** put them in `clips/` as `B_004_name.mp3` (any format ffmpeg reads), run
`python3 tools/pack.py clips library`, then type `sim sync library` in the running device. The clips supplied are
synthetic placeholders.

## How it is built

| Task | Priority | Job |
|---|---|---|
| usb | 5 | PCM ring to module, one byte out for each byte in |
| decoder | 4 | littlefs to ADPCM to PCM ring |
| call, modem | 3 | Call state machine; AT port |
| shell | 2 | UART commands |
| upload | 1 | Background clip upload |

`src/` holds the player, decoder and clip store, `device/` the tasks. Received bytes arrive through the FreeRTOS tick
hook, which plays the part of the interrupts. `third_party/` has FreeRTOS V11.3.3 and littlefs v2.11.3, unmodified.

## What it cannot show

- CPU load, stack use and exact timing. Linux schedules the process, and the FreeRTOS tick runs slightly slow.
- **Real A7602E-H behaviour. The phone's timing and buffering are assumptions.**
- STM32 drivers for USB, SPI and UART.
- The call's speech codec. Real calls will sound worse.

## Tests

    make test        # everything, about 2 minutes
    make test-san    # the device tests with address and undefined-behaviour checks

`tests/test_device.py` drives the device over its UART and compares what the phone heard with the expected audio, byte
for byte. It covers random clip combinations with other commands running, hang-ups at many moments, a lost module, flash
stalls, damaged clips, interrupted uploads, power cuts and reboots.

`make clean` removes everything that can be built again. Your clips and the recordings in `calls/` stay.

## Offline tool

`make message.wav ID="3 1 2" -B` renders a message to a file without a call, and `make listen` limits it to telephone
bandwidth. Both use `gsm_poc`, which works on a flash image file.

### Filesystem images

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

## Lessons for the firmware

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
- **Let the decoder wait for the clip store's mutex instead of polling it.** With polling, another task that took the
  mutex again and again starved the decoder and caused dropouts. Decode first, then wait briefly. Long reads such as a CRC
  check should release the mutex after every chunk.
- No heap is used (`LFS_NO_MALLOC`). Allocate `player_t` (11.8 kB) and `clip_store_t` (1.7 kB) statically. Those are
  64-bit PC sizes; they will be slightly smaller on the STM32.
