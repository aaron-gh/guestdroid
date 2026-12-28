#!/bin/sh
# Builds GuestDroidNet.apk (the guest's network agent; see AndroidManifest.xml) into $1.
# Signed with the AOSP test platform key, the key of Google's SDK system images (public: AOSP
# build/make/target/product/security), so that it holds the network factory permission there.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
out=${1:-$root/build/guest-lib}
sdk=${ANDROID_HOME:-$HOME/Library/Android/sdk}
bt=$(ls -d "$sdk"/build-tools/* | sort -V | tail -1)
plat=$(ls -d "$sdk"/platforms/android-* | sort -V | tail -1)
keys=$root/build/aosp-testkey
if [ ! -s "$keys/platform.pk8" ] || [ ! -s "$keys/platform.x509.pem" ]; then
	mkdir -p "$keys"
	for f in platform.pk8 platform.x509.pem; do
		curl -sf "https://android.googlesource.com/platform/build/+/refs/heads/main/target/product/security/$f?format=TEXT" | base64 -d > "$keys/$f"
	done
fi
w=$(mktemp -d)
mkdir -p "$w/stubs" "$w/classes" "$out"
javac -source 11 -target 11 -nowarn -d "$w/stubs" -classpath "$plat/android.jar" $(find "$here/stubs" -name '*.java')
javac -source 11 -target 11 -nowarn -d "$w/classes" -classpath "$w/stubs:$plat/android.jar" $(find "$here/java" -name '*.java')
"$bt/d8" --min-api 24 --lib "$plat/android.jar" --classpath "$w/stubs" --output "$w" $(find "$w/classes" -name '*.class')
"$bt/aapt2" link -o "$w/base.apk" --manifest "$here/AndroidManifest.xml" -I "$plat/android.jar"
(cd "$w" && zip -q base.apk classes.dex)
"$bt/zipalign" -f -p 4 "$w/base.apk" "$w/aligned.apk"
"$bt/apksigner" sign --v4-signing-enabled false --key "$keys/platform.pk8" --cert "$keys/platform.x509.pem" --out "$out/GuestDroidNet.apk" "$w/aligned.apk"
rm -rf "$w"
echo "Built $out/GuestDroidNet.apk"
