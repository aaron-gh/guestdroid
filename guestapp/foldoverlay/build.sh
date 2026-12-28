#!/bin/sh
# Builds GuestDroidFold.apk (a static resource overlay on the guest framework) into $1.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
out=${1:-$root/build/guest-lib}
sdk=${ANDROID_HOME:-$HOME/Library/Android/sdk}
bt=$(ls -d "$sdk"/build-tools/* | sort -V | tail -1)
plat=$(ls -d "$sdk"/platforms/android-* | sort -V | tail -1)
w=$(mktemp -d)
mkdir -p "$out"
"$bt/aapt2" compile -o "$w/res.zip" --dir "$here/res"
"$bt/aapt2" link -o "$w/base.apk" --manifest "$here/AndroidManifest.xml" -I "$plat/android.jar" "$w/res.zip"
"$bt/zipalign" -f -p 4 "$w/base.apk" "$w/aligned.apk"
key=$root/build/guestapp-key.jks
[ -s "$key" ] || keytool -genkeypair -keystore "$key" -storepass guestdroid -keypass guestdroid -alias gd \
	-keyalg RSA -keysize 2048 -validity 10000 -dname "CN=GuestDroid guest apps" >/dev/null 2>&1
"$bt/apksigner" sign --v4-signing-enabled false --ks "$key" --ks-pass pass:guestdroid --out "$out/GuestDroidFold.apk" "$w/aligned.apk"
rm -rf "$w"
echo "Built $out/GuestDroidFold.apk"
