# The project's own code is held to strict warnings; vendored littlefs is built with its defaults.
# WERROR= turns them into plain warnings, in case a newer compiler finds something new.
WERROR  ?= -Werror
PYTHON  ?= python3
LFS_DIR  = third_party/littlefs
DEFS     = -DLFS_NO_MALLOC -DLFS_NO_DEBUG -DLFS_NO_WARN -DLFS_NO_ERROR
CFLAGS   = -std=c11 -O2 -g -Wall -Wextra -Wconversion $(WERROR) -Isrc -Ihost -isystem $(LFS_DIR) $(DEFS)
SAN      = -fsanitize=address,undefined
CORE     = $(wildcard src/*.c) host/flash_sim.c
HEADERS  = $(wildcard src/*.h host/*.h $(LFS_DIR)/*.h)
LFS_SRC  = $(LFS_DIR)/lfs.c $(LFS_DIR)/lfs_util.c
RTOS     = third_party/FreeRTOS-Kernel
RTOS_SRC = $(wildcard $(RTOS)/*.c $(RTOS)/portable/Posix/*.c $(RTOS)/portable/Posix/utils/*.c $(RTOS)/portable/MemMang/*.c)
RTOS_INC = -isystem $(RTOS)/include -isystem $(RTOS)/portable/Posix -Idevice
DEVICE   = $(wildcard device/*.c)
ID      ?= 1 2 1
# Your own clips if there are any, otherwise the synthetic samples.
CLIPS   ?= $(if $(shell ls clips 2>/dev/null | grep -E '^(area|zone|alarm)_'),clips,samples)

all: gsm_poc gsm_device

liblfs.o: $(LFS_SRC) $(HEADERS)
	$(CC) -std=c11 -O2 -g $(DEFS) -r -nostdlib $(LFS_SRC) -o $@

liblfs_san.o: $(LFS_SRC) $(HEADERS)
	$(CC) -std=c11 -O2 -g $(SAN) $(DEFS) -r -nostdlib $(LFS_SRC) -o $@

gsm_poc: host/main.c $(CORE) $(HEADERS) liblfs.o
	$(CC) $(CFLAGS) $(CORE) host/main.c liblfs.o -o $@

librtos.o: $(RTOS_SRC) $(wildcard $(RTOS)/include/*.h) device/FreeRTOSConfig.h
	$(CC) -std=gnu11 -O2 -g $(RTOS_INC) -r -nostdlib $(RTOS_SRC) -o $@

# The simulated device: the same player and clip store, as FreeRTOS tasks.
gsm_device: $(DEVICE) $(wildcard device/*.h) $(CORE) $(HEADERS) liblfs.o librtos.o
	$(CC) $(CFLAGS) $(RTOS_INC) $(DEVICE) $(CORE) liblfs.o librtos.o -pthread -o $@

gsm_device_san: $(DEVICE) $(wildcard device/*.h) $(CORE) $(HEADERS) liblfs_san.o librtos.o
	$(CC) $(CFLAGS) $(SAN) $(RTOS_INC) $(DEVICE) $(CORE) liblfs_san.o librtos.o -pthread -o $@

test_core: tests/test_core.c $(CORE) $(HEADERS) liblfs_san.o
	$(CC) $(CFLAGS) $(SAN) $(CORE) tests/test_core.c liblfs_san.o -o $@

# Built again when a source clip, its folder or a text is newer. (A shell test, so file names may have spaces.)
library.lfs: $(if $(shell find $(CLIPS) messages.toml tools/pack.py tools/messages.py -newer library.lfs 2>/dev/null || echo missing),FORCE)
	$(PYTHON) tools/pack.py $(CLIPS) library
FORCE:

# What is inside the littlefs image? Fails if anything in it is wrong. Another image: make inspect IMAGE=saved.lfs
IMAGE ?= library.lfs
inspect: $(if $(filter library.lfs,$(IMAGE)),library.lfs)
	@$(PYTHON) tools/inspect_fs.py $(IMAGE)

# Speech from messages.toml with ElevenLabs, into clips/. The second make sees the new files.
tts:
	$(PYTHON) tools/tts.py
	@$(MAKE) --no-print-directory library.lfs
voices:
	@$(PYTHON) tools/tts.py --voices

samples:
	tools/make_samples.sh samples

# From source files through a littlefs image to a WAV you can listen to.
message.wav: gsm_poc library.lfs
	./gsm_poc image flash.img library.lfs
	./gsm_poc play flash.img $(ID) $@

test: gsm_poc gsm_device test_core
	./test_core
	$(PYTHON) tests/test_e2e.py
	$(PYTHON) tests/test_device.py
	$(PYTHON) tests/test_tts.py

# The device tests again with address and undefined-behaviour checks.
test-san: gsm_device_san
	GSM_DEVICE=gsm_device_san $(PYTHON) tests/test_device.py

.PHONY: all FORCE module module-check inspect tts voices samples test test-san listen sim clean

# Telephone bandwidth only (300-3400 Hz at 8 kHz). Real calls also apply a speech codec such as AMR.
listen: message.wav
	ffmpeg -v error -y -i message.wav -af highpass=f=300,lowpass=f=3400,aresample=8000 message-narrowband.wav

# The interactive simulator: device and phone side by side.
sim: gsm_device library.lfs
	@tools/sim.sh library.lfs

# The device with a real module on USB, instead of the simulated phone. Settings: module.conf.example
module: gsm_device library.lfs
	@test -f module.conf || { echo "First: cp module.conf.example module.conf && chmod 600 module.conf, then make module-check"; exit 1; }
	@./gsm_device --fs library.lfs --module module.conf
module-check:
	@$(PYTHON) tools/module_check.py

# Removes everything that can be built again. clips/ and the call recordings in calls/ stay.
clean:
	rm -f gsm_poc gsm_device gsm_device_san test_core liblfs.o liblfs_san.o librtos.o
	rm -f flash.img library.lfs message.wav message-narrowband.wav
	rm -rf library tools/__pycache__
