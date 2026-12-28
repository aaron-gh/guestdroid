#!/bin/sh
# Builds GuestDroidInput.apk (the guest's input method; see AndroidManifest.xml) into $1.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
out=${1:-$root/build/guest-lib}
sdk=${ANDROID_HOME:-$HOME/Library/Android/sdk}
bt=$(ls -d "$sdk"/build-tools/* | sort -V | tail -1)
plat=$(ls -d "$sdk"/platforms/android-* | sort -V | tail -1)
w=$(mktemp -d)
mkdir -p "$w/classes" "$w/gen" "$out"
"$bt/aapt2" compile -o "$w/res.zip" --dir "$here/res"
"$bt/aapt2" link -o "$w/base.apk" --manifest "$here/AndroidManifest.xml" -I "$plat/android.jar" --java "$w/gen" "$w/res.zip"
javac -source 8 -target 8 -nowarn -d "$w/classes" -classpath "$plat/android.jar" $(find "$here/java" "$w/gen" -name '*.java')
"$bt/d8" --min-api 24 --lib "$plat/android.jar" --output "$w" $(find "$w/classes" -name '*.class')
(cd "$w" && zip -q base.apk classes.dex)
"$bt/zipalign" -f -p 4 "$w/base.apk" "$w/aligned.apk"
key=$root/build/guestapp-key.jks
[ -s "$key" ] || keytool -genkeypair -keystore "$key" -storepass guestdroid -keypass guestdroid -alias gd \
	-keyalg RSA -keysize 2048 -validity 10000 -dname "CN=GuestDroid guest apps" >/dev/null 2>&1
"$bt/apksigner" sign --v4-signing-enabled false --ks "$key" --ks-pass pass:guestdroid --out "$out/GuestDroidInput.apk" "$w/aligned.apk"
rm -rf "$w"
echo "Built $out/GuestDroidInput.apk"
