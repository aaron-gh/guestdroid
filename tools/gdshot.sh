#!/bin/sh
# Mac-side: a screenshot of the running guest as PNG: the guest's screencap, or else gdsup's copy of
# the framebuffer (which frames shown directly by the host bypass).
S=${1:?serial}; OUT=${2:-build/logs/screen.png}
cd "$(dirname "$0")/.."
P=io.github.aaron_gh.guestdroid
mkdir -p "$(dirname "$OUT")" build/logs
R=$(adb -s "$S" shell "run-as $P sh -c 'V=\$(sed -n \"s/.*name=.selected.>\\(.*\\)<.*/\\1/p\" shared_prefs/guestdroid.xml); [ -n \"\$V\" ] && echo files/gd/versions/\$V/rootfs || echo files/gd/rootfs'" | tr -d '\r')
if T=30 tools/gdcmd.sh "$S" 'rm -f /data/local/tmp/gdshot.png; screencap -p /data/local/tmp/gdshot.png && echo ok' 2>/dev/null | grep -q ok; then
	adb -s "$S" exec-out run-as $P cat "$R/data/local/tmp/gdshot.png" > "$OUT" && [ -s "$OUT" ] && echo "$OUT" && exit 0
fi
adb -s "$S" shell "run-as $P sh -c 'rm -f files/gd/screen.ppm; for p in \$(pidof libgdsup.so); do kill -USR1 \$p; done; sleep 1; cat files/gd/screen.ppm'" > build/logs/screen.ppm
python3 -I tools/ppm2png.py build/logs/screen.ppm "$OUT" && echo "$OUT"
