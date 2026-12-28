#!/bin/sh
# Mac-side: copy a local shell script into the guest and run it there. Usage: gdsh.sh SERIAL SCRIPT
S=${1:?serial}; F=${2:?script}
adb -s "$S" push "$F" /data/local/tmp/gd/script.sh >/dev/null
adb -s "$S" shell 'run-as io.github.aaron_gh.guestdroid cp /data/local/tmp/gd/script.sh files/gd/rootfs/.gd/script.sh'
exec "$(dirname "$0")/gdx.sh" "$S" 'sh /.gd/script.sh'
