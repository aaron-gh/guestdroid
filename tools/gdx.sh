#!/bin/sh
# Mac-side helper: run a guest command on a device as the app user. Usage: gdx.sh SERIAL 'guest shell command'
S=$1; shift
adb -s "$S" shell "P=io.github.aaron_gh.guestdroid; L=\$(dirname \$(pm path \$P | cut -d: -f2))/lib/arm64; run-as \$P env GD_LIB=\$L V=$V timeout ${T:-30} sh /data/local/tmp/gd/gd-run.sh /system/bin/sh -c '$*'" 2>&1 | grep -v "unused DT entry"
