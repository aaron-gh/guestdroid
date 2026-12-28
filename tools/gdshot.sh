#!/bin/sh
# Mac-side: ask the running gdsup for a framebuffer screenshot and save it as PNG.
S=${1:?serial}; OUT=${2:-build/logs/screen.png}
cd "$(dirname "$0")/.."
P=io.github.aaron_gh.guestdroid
adb -s "$S" shell "run-as $P sh -c 'rm -f files/gd/screen.ppm; for p in \$(pidof libgdsup.so); do kill -USR1 \$p; done; sleep 1; cat files/gd/screen.ppm'" > build/logs/screen.ppm
python3 -I tools/ppm2png.py build/logs/screen.ppm "$OUT" && echo "$OUT"
