#!/bin/sh
# Mac-side: boot an installed Android version in the app and collect its logs.
# Usage: gdtry.sh SERIAL VERSION_ID [SECONDS]   (logs in build/logs/<id>-guest.log, -kmsg.log)
S=${1:?serial}; V=${2:?version id}; T=${3:-90}
P=io.github.aaron_gh.guestdroid
cd "$(dirname "$0")/.." && mkdir -p build/logs
adb -s "$S" shell "am force-stop $P; am start -a $P.action.START --es version $V -f 0x10008000 -n $P/.MainActivity" >/dev/null
sleep "$T"
adb -s "$S" shell "run-as $P sh -c 'cat files/gd/prepare.log files/gd/guest.log'" > "build/logs/$V-guest.log"
grep -a "\] K " "build/logs/$V-guest.log" > "build/logs/$V-kmsg.log"
wc -l "build/logs/$V-guest.log" "build/logs/$V-kmsg.log"
