# Changelog

Newest first, for the `littlefs` branch. The design doc is kept outside this repo; its matching version is in brackets.

## 2026-12-29

- The project is now open source under 0BSD, see `LICENSE`. FreeRTOS and littlefs in `third_party/` keep their own licenses.

## 2026-12-16

### Real SIMCom module

- `make module` runs the device with a module on USB instead of the simulated phone. Ports, PIN, phone number and audio
  commands are in `module.conf`. `make module-check` finds the ports and reports firmware, SIM, network and audio support.
- Start-up now checks the SIM, its PIN and the network. A wrong stored PIN costs one try at most.
- New commands `module`, `pin` and `at`, a log of all AT traffic without PINs, and `set pace timer` for a module that sends no
  audio. `tools/phone.py` can ask for a PIN and take time to find a network.

### Manifest and updates (design doc 1.3)

- `88a1df5` `cat` in the simulator: text files, the manifest as a list, a clip's text and header. `make inspect` shows
  the same tree as the device.
- `95ec25b` `make inspect` looks inside a littlefs image, checks every CRC and the manifest, and fails if anything is
  wrong. It can also export the clips as WAV.
- `6ef59fd` `audio/manifest.bin` lists every clip with its size and CRC. Updates send only what differs, work on a running
  device, and can be resumed after a power cut. New commands `verify` and `verify full`.
- `10a1a5f` ElevenLabs uses `eleven_v4`, and `language` is required in `messages.toml`.

**When updating:** set `model_id = "eleven_v4"` and `language` in your `messages.toml`. Run `make library.lfs` and restart
the simulator, since images made before `6ef59fd` have no manifest.

### ElevenLabs and new names (design doc 1.2)

- `6a3d7fe` Texts in `messages.toml` become clips with `make tts`. Only new and changed texts are generated, and your own
  recordings are never overwritten.
- `6a3d7fe` Tab completion in the simulator.
- `6a3d7fe` Categories A, B and C are now area, zone and alarm. The clip header stores the spoken text and grows from 16 to
  64 bytes.

**When updating:** rename clips from `A_`, `B_` and `C_` to `area_`, `zone_` and `alarm_`, and build the image again. Older
images do not load.

## 2026-12-15

### Simulator

- `3ee4833` `make clean`, and setup with system-wide Python packages on Arch and Debian.
- `2cd8a5a` Interactive simulator: the device as FreeRTOS tasks with a UART command line, calling a simulated phone.

### littlefs (design doc 1.1)

- `5b2c522` Each clip is a file in one 15 MB littlefs partition, instead of a packed library in two slots. Single clips can
  be replaced, safely even if the power fails.

### First POC (design doc 1.0)

- `708e78f` Ordinary audio files to IMA ADPCM, a simulated flash chip, and one message played to a WAV file or a simulated
  call. Still available on `main`.
