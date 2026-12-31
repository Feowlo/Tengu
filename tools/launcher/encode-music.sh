#!/bin/bash
# WAV and .set files of make-music.py -> OGG Vorbis with the comments pe/audio/music.cpp reads.
#   encode-music.sh IN OUT
#   encode-music.sh stretch SOURCES     the tempo changes of the sets (SOURCES/stretched/*_in.wav)
set -e
if [ "$1" = stretch ]; then
  cd "$2/stretched"
  ffmpeg -v error -y -i garden_in.wav -af rubberband=tempo=1.034482759:transients=crisp -ar 48000 -c:a pcm_s24le garden.wav
  ffmpeg -v error -y -i smile_in.wav -af rubberband=tempo=0.9375:transients=crisp -ar 48000 -c:a pcm_s24le smile.wav
  ffmpeg -v error -y -i sky_in.wav -af rubberband=tempo=0.970588235:transients=smooth -ar 48000 -c:a pcm_s24le sky.wav
  ffmpeg -v error -y -i calm_in.wav -af rubberband=tempo=1.03125:transients=smooth -ar 48000 -c:a pcm_s24le calm.wav
  exit
fi
mkdir -p "$2"
for s in "$1"/*.set; do
  n=$(basename "$s" .set)
  read -r l t < "$s"
  ffmpeg -v error -y -i "$1/$n.wav" -map_metadata -1 -c:a libvorbis -q:a 4 -metadata SETLENGTH="$l" -metadata SELFTAIL="$t" "$2/$n.ogg"
done
