#!/bin/sh
# Synthetic placeholder clips in deliberately mixed formats, levels, rates and channel counts.
# Needs an ffmpeg with the flite filter. The texts are those of messages.toml.
set -e
out="${1:-samples}"
mkdir -p "$out"
say() { # file text volume ffmpeg-options...
    f=$1; t=$2; vol=$3; shift 3
    ffmpeg -v error -y -f lavfi -i "flite=text='$t':voice=slt" -af "volume=$vol,adelay=400:all=1,apad=pad_dur=0.6" "$@" "$out/$f"
}
say area_001_building-complex-number-four.mp3  'Building complex number four.'  1.0  -ar 44100 -ac 2 -b:a 128k
say area_002_north-warehouse.opus              'North warehouse.'               0.3  -ar 48000 -c:a libopus -b:a 32k
say area_003_main-office-building.wav          'Main office building.'          0.1  -ar 22050
say zone_001_main-entrance.m4a                 'Main entrance.'                 0.5  -ar 44100 -c:a aac
say zone_002_server-room.opus                  'Server room, ground floor.'     0.15 -ar 48000 -c:a libopus -b:a 32k
say zone_003_loading-dock.mp3                  'Loading dock.'                  1.0  -ar 22050 -b:a 32k
say alarm_001_burglary.m4a                     'Burglary.'                      0.6  -ar 48000 -ac 2 -c:a aac
say alarm_002_fire-alarm.mp3                   'Fire alarm.'                    0.8  -ar 44100 -b:a 128k
say alarm_003_evacuation.mp3 'Evacuation. Leave the building now by the nearest emergency exit. Do not use the lifts. Wait at the assembly point until you are told that it is safe to return.' 0.6 -ar 44100 -b:a 64k
