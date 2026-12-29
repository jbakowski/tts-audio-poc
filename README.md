# GSM voice message playback: simulator and POC

Texts become speech with ElevenLabs, the clips go into a littlefs image, and a simulated device calls you and plays a
message made of three clips:

| Part | Example |
|---|---|
| Area | "Building complex number four" |
| Zone | "Main entrance" |
| Alarm | "Burglary" |

The device is one C process running FreeRTOS tasks, with a UART command line. The cellular module and the phone at the other end are a
separate process, so you can answer, listen and hang up.

Changes are listed in [CHANGELOG.md](CHANGELOG.md). Branches: `littlefs` is this version. `main` has the first POC, with a packed clip library and no simulator.

## Start

Needs gcc, make, ffmpeg and Python 3.11 or newer with numpy and littlefs-python. tmux is optional.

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

`make sim` builds everything, makes a littlefs image and opens the device and the phone side by side.
Without tmux, use two terminals: `tools/phone.py` and `./gsm_device --fs library.lfs`.

    gsm:/> call 1 2 1          area 1, zone 2, alarm 1: the phone rings: press a in its window to answer, d to decline, h to hang up
    gsm:/> status              works during a call, like every other command
    gsm:/> hangup

Calls play on your speakers through pacat, aplay or ffplay, whichever works, and are saved in `calls/`.

Until you make your own clips, the simulator uses synthetic placeholders from `samples/`.

## Your own messages

**With ElevenLabs.** The texts, their `language` and the voice are in `messages.toml`. A device holds one language. To
change it, set `language` and translate the texts; the next `make tts` generates every clip again.

    read -rs ELEVENLABS_API_KEY && export ELEVENLABS_API_KEY    # paste the key, then Enter
    make voices                 # copy an ID into messages.toml as voice_id
    python3 tools/tts.py --dry-run    # what would be generated, and how many characters
    make tts                    # writes clips/area_001.wav and so on, and the image
    make sim

Run `make tts` again after changing a text: only new and changed texts are generated, so nothing is paid for twice.
`python3 tools/tts.py --force` generates everything again. Clips whose text is gone from `messages.toml` are deleted.

**With your own recordings.** Put them in `clips/` as `zone_004_name.mp3`, in any format ffmpeg reads. They replace
the generated clip with the same number and are never overwritten. Areas and zones can be 4 seconds long, alarms 20.

**In a running simulator:** run `make tts` (or `make library.lfs` for your own recordings) in another terminal, then type
`sim sync`. Only changed clips are uploaded, also while the device is in use (see "Updates" below). As soon as `clips/` has one clip, the placeholders are no longer used.

## A real module instead of the simulated phone

The device only sees two serial ports, so a SIMCom module on USB can take the place of `tools/phone.py`. Then it calls a
real phone. **Not tried with a real module yet.**

    make module-check                                   # finds the ports; shows firmware, SIM, network, audio support
    cp module.conf.example module.conf && chmod 600 module.conf     # ports, PIN, phone number
    make module
    gsm:/> call 1 2 1 +48123456789

- **Firmware:** audio over USB on the A7602E-H needs SIMCom's custom firmware. Public documents for this module do not
  mention it. The commands in `module.conf.example` come from their note for the SIM7600; change them if yours differ.
- **SIM PIN:** put it in `module.conf`, or type `pin 1234` when asked. The stored PIN is only sent while all three tries are
  left, so a wrong one costs one try, however often you restart. It never appears on screen or in the log, and git ignores
  `module.conf`.
- **Access:** your user needs the group `uucp` on Arch, or `dialout` on Debian and Ubuntu. Stop ModemManager, which may take
  the ports.
- **When something goes wrong:** `module` shows the state and the audio rate of the last call, `at log on` shows all AT
  traffic, and `at AT+CSQ` sends a command. `module.log` keeps everything with times.
- **No sound and the call ends after 2 seconds:** the module sends no audio, so nothing sets the pace. Try `set pace timer`.
- Numbers shorter than six digits are refused, so that no test calls an emergency number.

## UART commands

| Command | Purpose |
|---|---|
| `call AREA ZONE ALARM [number]`, `hangup`, `status` | Calls |
| `set repeats N`, `set lead-in MS`, `set repeat-gap MS`, `set pace module\|timer` | How messages are played |
| `list`, `rm area 4` | Voice clips; `list` checks every CRC |
| `verify`, `verify full` | Compares the clips with the manifest; `full` also reads all audio |
| `ls`, `cd`, `pwd`, `tree`, `df` | Walk the filesystem |
| `cat FILE`, `cat zone 1` | Reads a file: text, the manifest as a list, or a clip's text and header |
| `info area 1`, `info FILE`, `hexdump FILE [offset] [length]` | Header only; raw bytes |
| `module`, `module restart`, `pin 1234` | State of the module; start it again; unlock the SIM |
| `at AT+CSQ`, `at log on` | Send an AT command; show all AT traffic |
| `stats` | Tasks, flash operations, heap |
| `sim help` | Simulator-only tricks, below |

| Simulator only | Effect |
|---|---|
| `sim flash-busy 500` | Flash cannot be read for 500 ms, as during an erase |
| `sim timing typical\|worst\|off` | Flash speed, from the MX25L51273G datasheet |
| `sim corrupt zone 2` | Flips one bit in a clip |
| `sim sync [FOLDER]` | Updates the device to the clips in a folder, in the background; `library` by default |
| `sim power-cut [N]` | Cuts the power now, or during flash write N from now |
| `sim reboot` | Restarts the program; only the flash keeps its contents |
| `sim save FILE` | Saves the partition; open it with `littlefs-python extract` |

Every command ends with `OK` or `ERROR: reason`. Lines starting with `+` or `[` come from other tasks at any time.
Arrow up recalls earlier commands, and Ctrl-D stops the simulator.

**Tab** completes commands, files and clip numbers. After `call` it lists the areas, then the zones, then the alarms,
each with its text.

**Use another terminal program:** `./gsm_device --fs library.lfs --uart pty` prints a port for `picocom`, or for your
own scripts.

**Run a script:** `printf 'sim wait\ncall 1 2 1\nsim wait\n' | ./gsm_device --fs library.lfs`, with
`tools/phone.py --auto-answer 1` running.

## Updates

`tools/pack.py` writes `audio/manifest.bin`, a list of every clip with its size and CRC. An update goes like this:

1. The app sends the manifest. The device refuses it, and changes nothing, if it is damaged or the set does not fit.
2. The device removes clips that are not in the manifest.
3. It compares the rest by the CRC in each header, and the app sends only what is missing or different.
4. It reads all audio once, and the app sends any damaged clip again.

The manifest's own CRC is the number of the set, for example `3facea0f`. If the app and the device have the same number and
the device reports the set as complete, they hold the same clips.

- **Nothing needs a restart.** A clip is replaced in one step. During a call the update waits, and the next call uses the
  new clips.
- **After a power cut** the device reports at start-up how many clips are still to come. `sim sync` again finishes the job.
- **A call during an unfinished update** still plays, and says which clips are not the version in the manifest.
- A CRC finds accidental damage. It does not prove who made the files; that would need a signature.

| Check, flash time at 20 MHz SPI | 150 clips | 270 clips |
|---|---|---|
| Which set is this (reads the manifest) | 4 ms | 4 ms |
| Are the three clips of a call up to date | 5 ms | 5 ms |
| `verify`: every header | 1.3 s | 2.3 s |
| `verify full`: all audio | 4.0 s | 7.1 s |

`verify` is slow for what it reads because littlefs searches the folder for every file it opens. So the check at start-up
runs in the background.

## How it is built

| Task | Priority | Job |
|---|---|---|
| usb | 5 | PCM ring to module, one byte out for each byte in |
| decoder | 4 | littlefs to ADPCM to PCM ring |
| call, modem | 3 | Call state machine; AT port, SIM, network |
| shell | 2 | UART commands |
| upload | 1 | Check at start-up, background updates |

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

`tests/test_tts.py` goes from texts to a phone call with a local stand-in for the ElevenLabs API. It needs no key.

`make clean` removes everything that can be built again. `clips/` and the recordings in `calls/` stay.

## Offline tool

`make message.wav ID="3 1 2" -B` renders a message to a file without a call, and `make listen` limits it to telephone
bandwidth. Both use `gsm_poc`, which works on a flash image file.

### Filesystem images

    ./gsm_poc image flash.img library.lfs    # program a whole image, as in production
    ./gsm_poc sync  flash.img library        # update to the clips in a folder, sending only what differs
    ./gsm_poc list  flash.img                # clips on the device and space used

**Look inside an image** before it is combined with the application:

    make inspect                                   # library.lfs: the files as on the device, each one checked
    make inspect IMAGE=saved.lfs                   # a partition from "sim save", or a 64 MB flash dump
    python3 tools/inspect_fs.py --wav /tmp/clips   # and decode every clip to a WAV file

It never changes the file, and it fails if anything in the image is wrong, so a build script can use it as a check. For
browsing by hand, littlefs-python has a shell of its own: `littlefs-python repl library.lfs --block-size 4096
--name-max 31`, with `tree`, `cat` and `xxd`. Careful: its `rm`, `mv` and `put` change the image file.

`tools/pack.py` writes `library/audio/area/001.ima` and so on, the manifest, and `library.lfs`, an image of that folder built with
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
- No heap is used (`LFS_NO_MALLOC`). Allocate `player_t` (12.0 kB), `clip_store_t` (1.7 kB) and a `manifest_reader_t`
  (0.4 kB) for each task that reads the manifest statically. Those are
  64-bit PC sizes; they will be slightly smaller on the STM32.

## License

[0BSD](LICENSE): use, change, sell and share it for any purpose, without credit. No warranty.

This does not cover `third_party/`, which keeps its own licenses: FreeRTOS is [MIT](third_party/FreeRTOS-Kernel/LICENSE.md),
littlefs is [BSD-3-Clause](third_party/littlefs/LICENSE.md). Include both notices when you distribute the firmware or
other builds that contain them.
