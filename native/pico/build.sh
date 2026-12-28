#!/bin/sh
# Builds libttspico.so (SVOX Pico TTS engine, Apache 2.0) for Android 7.0 and 7.1 guests from the
# last AOSP external/svox source. The 7.x arm64 images ship Pico built from older source, whose
# picokpr.c reads 32-bit values from the language data with int multiplications that go wrong in
# 64-bit builds: the speech is not words. The guest's libcutils and libexpat are used at run time.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
out=${1:-$root/build/guest-lib}
sdk=${ANDROID_HOME:-$HOME/Library/Android/sdk}
ndk=${ANDROID_NDK:-$sdk/ndk/27.3.13750724}
bin=$(ls -d "$ndk"/toolchains/llvm/prebuilt/* | head -1)/bin
commit=c5a33e4fdc55b63d4aa33aecefcc91b63da921e7
dl=$root/build/pico
mkdir -p "$dl" "$out"
[ -s "$dl/pico.tar.gz" ] || curl -sfL -o "$dl/pico.tar.gz" \
	"https://android.googlesource.com/platform/external/svox/+archive/$commit/pico.tar.gz"
w=$(mktemp -d)
trap 'rm -rf "$w"' EXIT
mkdir "$w/src" "$w/stub" "$w/obj"
tar xzf "$dl/pico.tar.gz" -C "$w/src" lib tts compat/include
# Link-time stand-ins with the guest libraries' sonames.
"$bin/aarch64-linux-android24-clang" -Wl,-z,max-page-size=16384 -shared -fPIC -Wl,-soname,libcutils.so -o "$w/stub/libcutils.so" "$here/cutils_stub.c"
"$bin/aarch64-linux-android24-clang" -Wl,-z,max-page-size=16384 -shared -fPIC -Wl,-soname,libexpat.so -o "$w/stub/libexpat.so" "$here/expat_stub.c"
for f in "$w"/src/lib/*.c; do
	"$bin/aarch64-linux-android24-clang" -c -fPIC -O2 -w -o "$w/obj/$(basename "$f" .c).o" "$f"
done
"$bin/aarch64-linux-android24-clang++" -Wl,-z,max-page-size=16384 -shared -fPIC -O2 -w -static-libstdc++ -fno-exceptions -fno-rtti \
	-Wl,-soname,libttspico.so -I"$here/include" -I"$w/src/lib" -I"$w/src/compat/include" \
	-o "$out/libttspico.so" "$w"/src/tts/com_svox_picottsengine.cpp "$w"/src/tts/svox_ssml_parser.cpp \
	"$w"/obj/*.o -L"$w/stub" -lcutils -lexpat -llog -lm
echo "Built $out/libttspico.so"
