# The project's own code is held to strict warnings; vendored littlefs is built with its defaults.
LFS_DIR  = third_party/littlefs
DEFS     = -DLFS_NO_MALLOC -DLFS_NO_DEBUG -DLFS_NO_WARN -DLFS_NO_ERROR
CFLAGS   = -std=c11 -O2 -g -Wall -Wextra -Wconversion -Werror -Isrc -Ihost -isystem $(LFS_DIR) $(DEFS)
SAN      = -fsanitize=address,undefined
CORE     = $(wildcard src/*.c) host/flash_sim.c
HEADERS  = $(wildcard src/*.h host/*.h $(LFS_DIR)/*.h)
LFS_SRC  = $(LFS_DIR)/lfs.c $(LFS_DIR)/lfs_util.c
ID      ?= 1 2 1

all: gsm_poc

liblfs.o: $(LFS_SRC) $(HEADERS)
	$(CC) -std=c11 -O2 -g $(DEFS) -r -nostdlib $(LFS_SRC) -o $@

liblfs_san.o: $(LFS_SRC) $(HEADERS)
	$(CC) -std=c11 -O2 -g $(SAN) $(DEFS) -r -nostdlib $(LFS_SRC) -o $@

gsm_poc: host/main.c $(CORE) $(HEADERS) liblfs.o
	$(CC) $(CFLAGS) $(CORE) host/main.c liblfs.o -o $@

test_core: tests/test_core.c $(CORE) $(HEADERS) liblfs_san.o
	$(CC) $(CFLAGS) $(SAN) $(CORE) tests/test_core.c liblfs_san.o -o $@

library.lfs: tools/pack.py $(wildcard clips/*)
	python3 tools/pack.py clips library

samples:
	tools/make_samples.sh clips

# From source files through a littlefs image to a WAV you can listen to.
message.wav: gsm_poc library.lfs
	./gsm_poc image flash.img library.lfs
	./gsm_poc play flash.img $(ID) $@

test: gsm_poc test_core
	./test_core
	python3 tests/test_e2e.py

.PHONY: all samples test listen

# Telephone bandwidth only (300-3400 Hz at 8 kHz). Real calls also apply a speech codec such as AMR.
listen: message.wav
	ffmpeg -v error -y -i message.wav -af highpass=f=300,lowpass=f=3400,aresample=8000 message-narrowband.wav
