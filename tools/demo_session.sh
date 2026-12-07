#!/bin/sh
# Scripted session through the first mission, driven by synthetic input (coordinates are in the 480x320 landscape screen, origin top-left):
#   title -> NEW GAME (352,208) -> YES (150,242) -> loading -> tutorial level -> click "Continue" (95,30) x5.
# Optional steering with emulated tilt after the tutorial. Frames land in WORKDIR/frames. NOT deterministic: the game's clock is the real wall clock, so enemy
# timing varies run to run and a stationary Jacob can die (you then get the "Replay / Main Menu" screen).
#   usage:  sh tools/demo_session.sh WORKDIR [steer]
HERE="$(cd "$(dirname "$0")" && pwd)"; W="$(cd "$1" && pwd)"; STEER=""; [ "$2" = "steer" ] && STEER='--move 7950:-1,0;8200:0,0;8300:1,0;8550:0,0;8650:0,-1;8900:0,0;9050:0,1;9300:0,0'
mkdir -p "$W/frames"; cd "$W"; rm -f frames/*
sh "$HERE/run.sh" "$W" --language en --max-frames 9550 \
  --inject "4350:click:352,208;4950:click:150,242;5300:click:95,30;5700:click:95,30;6100:click:95,30;6450:click:95,30;6750:click:95,30;7050:click:95,30;7350:click:95,30;7650:click:95,30" \
  $STEER --dump-frames "$W/frames" --dump-every 100 --dump-max 60
echo "frames written to $W/frames (PPM; convert with PIL: Image.open(f).save('x.png'))"
