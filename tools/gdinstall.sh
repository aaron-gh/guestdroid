#!/bin/sh
# Mac-side: install Android versions in GuestDroid on a device, one after another, accepting
# Google's licence (debuggable builds; TestReceiver). Usage: gdinstall.sh SERIAL API...
# API is the repository API level (24, 27, 37.0, ...); TAG (default, google_apis,
# google_apis_playstore) selects the image, default by default.
S=${1:?serial}; shift
P=io.github.aaron_gh.guestdroid
for api in "$@"; do
	tag=${TAG:-default}; id=android-$api-$tag
	adb -s "$S" shell "am force-stop $P"; adb -s "$S" logcat -c
	# TestReceiver: without the app's screens coming to the front.
	adb -s "$S" shell "cmd deviceidle tempwhitelist -d 120000 $P >/dev/null; am broadcast -n $P/.TestReceiver -a $P.test.INSTALL --es path 'system-images;android-$api;$tag;arm64-v8a'" >/dev/null
	t0=$(date +%s)
	while :; do
		sleep 10
		if adb -s "$S" shell "run-as $P ls files/gd/versions/$id/installed.properties" >/dev/null 2>&1; then
			echo "$id installed in $(( $(date +%s) - t0 )) s, $(adb -s "$S" shell "run-as $P du -sh files/gd/versions/$id" | cut -f1)"; break
		fi
		f=$(adb -s "$S" logcat -d -v brief | grep -A3 "W/GuestDroid.*Install failed" | head -4)
		if [ -n "$f" ]; then echo "$id FAILED: $f"; break; fi
		if [ $(( $(date +%s) - t0 )) -gt 1800 ]; then echo "$id TIMEOUT"; break; fi
	done
done
