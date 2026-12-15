CFLAGS  = -std=c11 -O2 -g -Wall -Wextra -Wconversion -Werror -Isrc -Ihost
CORE    = $(wildcard src/*.c)
DEPS    = $(CORE) $(wildcard src/*.h host/*.h) host/flash_sim.c
ID     ?= 1 2 1

all: gsm_poc

gsm_poc: host/main.c $(DEPS)
	$(CC) $(CFLAGS) $(CORE) host/flash_sim.c host/main.c -o $@

test_core: tests/test_core.c $(DEPS)
	$(CC) $(CFLAGS) -fsanitize=address,undefined $(CORE) host/flash_sim.c tests/test_core.c -o $@

library.bin: tools/pack.py $(wildcard clips/*)
	python3 tools/pack.py clips $@

samples:
	tools/make_samples.sh clips

# One command from source files to a WAV you can listen to.
message.wav: gsm_poc library.bin
	./gsm_poc load flash.img library.bin
	./gsm_poc play flash.img $(ID) $@

test: gsm_poc test_core
	./test_core
	python3 tests/test_e2e.py

.PHONY: all samples test listen

# Telephone bandwidth only (300-3400 Hz at 8 kHz). Real calls also apply a speech codec such as AMR.
listen: message.wav
	ffmpeg -v error -y -i message.wav -af highpass=f=300,lowpass=f=3400,aresample=8000 message-narrowband.wav
