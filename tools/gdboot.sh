#!/bin/sh
# Mac-side: reset volatile guest state and boot guest init for T seconds; logs to build/logs.
S=${1:?serial}
cd "$(dirname "$0")/.." && mkdir -p build/logs
adb -s "$S" push tools/gd-run.sh tools/prepare-rootfs.sh build/rootfs/init build/guest-bin /data/local/tmp/gd/ >/dev/null
adb -s "$S" shell 'run-as io.github.aaron_gh.guestdroid sh -c "mkdir -p files/gd/rootfs/.gd/bin && cp /data/local/tmp/gd/guest-bin/* files/gd/rootfs/.gd/bin/ && chmod 755 files/gd/rootfs/.gd/bin/* && cp /data/local/tmp/gd/init files/gd/rootfs/init && chmod 750 files/gd/rootfs/init"'
adb -s "$S" shell "run-as io.github.aaron_gh.guestdroid sh -c 'TMPDIR=\$PWD/cache GD_LOGLEVEL=${GD_LOGLEVEL:-5} sh /data/local/tmp/gd/prepare-rootfs.sh files/gd/rootfs'" >/dev/null
T=${T:-60} tools/gdx.sh "$S" 'exec /init --second-stage' > build/logs/guest.log 2>&1 &
sleep "${T:-60}"; sleep 3
# Stop every process of the app user (guest daemons outlive gdsup).
adb -s "$S" shell 'run-as io.github.aaron_gh.guestdroid kill -9 -1' >/dev/null 2>&1
wait
adb -s "$S" shell 'run-as io.github.aaron_gh.guestdroid cat files/gd/rootfs/dev/kmsg' > build/logs/kmsg.log
wc -l build/logs/guest.log build/logs/kmsg.log
