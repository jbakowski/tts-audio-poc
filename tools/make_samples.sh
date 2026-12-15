#!/bin/sh
# Synthetic placeholder clips in deliberately mixed formats, levels, rates and channel counts.
set -e
out="${1:-clips}"
mkdir -p "$out"
say() { # file text voice volume ffmpeg-options...
    f=$1; t=$2; v=$3; vol=$4; shift 4
    ffmpeg -v error -y -f lavfi -i "flite=text='$t':voice=$v" -af "volume=$vol,adelay=400:all=1,apad=pad_dur=0.6" "$@" "$out/$f"
}
say A_001_alarm-activated.mp3   'Alarm activated.'            slt 1.0  -ar 44100 -ac 2 -b:a 128k
say A_002_test-message.opus     'This is a test message.'     slt 0.3  -ar 48000 -c:a libopus -b:a 32k
say A_003_power-failure.wav     'Mains power failure.'        slt 0.1  -ar 22050
say B_001_main-entrance.m4a     'Main entrance.'              slt 0.5  -ar 44100 -c:a aac
say B_002_building-two.opus     'Building two, ground floor.' slt 0.15 -ar 48000 -c:a libopus -b:a 32k
say B_003_server-room.mp3       'Server room.'                slt 1.0  -ar 22050 -b:a 32k
say C_001_call-control.m4a      'Please call the control room as soon as possible. If nobody answers, contact the duty manager. Do not enter the building until you have spoken to a member of the security team.' slt 0.6 -ar 48000 -ac 2 -c:a aac
say C_002_no-action.mp3         'No action is required.'      slt 0.8  -ar 44100 -b:a 128k
