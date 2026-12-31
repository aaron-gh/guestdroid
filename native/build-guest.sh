#!/bin/sh
# Builds the static guest-side helpers (run inside the guest, independent of its bionic).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
sdk=${ANDROID_HOME:-$HOME/Library/Android/sdk}
ndk=${ANDROID_NDK:-$sdk/ndk/27.3.13750724}
cc=$(ls -d "$ndk"/toolchains/llvm/prebuilt/* | head -1)/bin/aarch64-linux-android31-clang
out=${1:-$here/../build/guest-bin}
lib=${2:-$here/../build/guest-lib}
mkdir -p "$out"
# Guest HAL modules: Android 7.0 API level (the guest's bionic) and the 7.1 HAL headers.
cc24=$(dirname "$cc")/aarch64-linux-android24-clang
mkdir -p "$lib"
"$cc24" -Wl,-z,max-page-size=16384 -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -Wno-gnu-designator -I"$here/aosp-include" \
	-o "$lib/audio.primary.gd.so" "$here/audiohal/audio_hw.c"
echo "Built $lib/audio.primary.gd.so"
# hwcomposer.gd: the HWC1 device (7.1 headers) and the HWC2 device (Android 11 headers).
obj=$(mktemp -d)
"$cc24" -c -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -Wno-gnu-designator -I"$here/aosp-include" \
	-o "$obj/hwc1.o" "$here/hwcomposer/hwcomposer.c"
"$cc24" -c -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -Wno-gnu-designator -I"$here/aosp-include-11" -I"$here/gralloc" -I"$here/gralloc5" \
	-o "$obj/hwc2.o" "$here/hwcomposer/hwc2.c"
"$cc24" -Wl,-z,max-page-size=16384 -shared -o "$lib/hwcomposer.gd.so" "$obj/hwc1.o" "$obj/hwc2.o" -ldl
rm -rf "$obj"
echo "Built $lib/hwcomposer.gd.so"
# libgdc.so (see native/libgdc): linked against a stub with the guest libc++'s soname.
stub=$(mktemp -d)
"$cc24" -Wl,-z,max-page-size=16384 -shared -fPIC -Wl,-soname,libc++.so -o "$stub/libc++.so" "$here/libgdc/cxxstub.c"
"$cc24" -Wl,-z,max-page-size=16384 -shared -fPIC -O2 -Wall -Wextra -nostdlib++ -Wl,-soname,libgdc.so -Wl,--no-as-needed -L"$stub" -l:libc++.so \
	-o "$lib/libgdc.so" "$here/libgdc/libgdc.c"
echo "Built $lib/libgdc.so"
# libhidltransport.so (see native/libhidltransport): depends on libhidlbase.so only.
"$cc24" -Wl,-z,max-page-size=16384 -shared -fPIC -Wl,-soname,libhidlbase.so -o "$stub/libhidlbase.so" "$here/libhidltransport/hidltransport.c"
"$cc24" -Wl,-z,max-page-size=16384 -shared -fPIC -nostdlib++ -Wl,-soname,libhidltransport.so -Wl,--no-as-needed -L"$stub" -l:libhidlbase.so \
	-o "$lib/libhidltransport.so" "$here/libhidltransport/hidltransport.c"
rm -rf "$stub"
echo "Built $lib/libhidltransport.so"
for m in power sensors; do
	"$cc24" -Wl,-z,max-page-size=16384 -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -Wno-gnu-designator -I"$here/aosp-include" \
		-o "$lib/$m.gd.so" "$here/$m/$m.c"
	echo "Built $lib/$m.gd.so"
done
# Gralloc 0 module for the composer service with buffers from the phone's allocator (native/gralloc).
"$cc24" -Wl,-z,max-page-size=16384 -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -I"$here/aosp-include" -I"$here/gralloc5" \
	-o "$lib/gralloc.gdhost.so" "$here/gralloc/gralloc_host.c" -ldl
echo "Built $lib/gralloc.gdhost.so"
# The phone's mapper under its own name, importing the handles of older guests' gralloc (native/gralloc).
"$cc" -Wl,-z,max-page-size=16384 -std=c2x -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -I"$here/aosp-include-17" \
	-o "$lib/mapper.gdwrap.so" "$here/gralloc/mapper_wrap.c" -ldl
echo "Built $lib/mapper.gdwrap.so"
# Compatibility libraries for the phone's GPU driver in older guests (native/compat).
"$(dirname "$cc")/aarch64-linux-android29-clang" -Wl,-z,max-page-size=16384 -shared -fPIC -O2 -Wall -Wextra \
	-Wl,-soname,lgdbinder_ndk.so -Wl,--version-script,"$here/compat/binder_ndk.map" \
	-o "$lib/lgdbinder_ndk.so" "$here/compat/binder_ndk.c" -lbinder_ndk -ldl
echo "Built $lib/lgdbinder_ndk.so"
"$cc24" -Wl,-z,max-page-size=16384 -shared -fPIC -O2 -Wall -Wextra \
	-Wl,-soname,lgdlog.so -Wl,--version-script,"$here/compat/log.map" -o "$lib/lgdlog.so" "$here/compat/log.c" -llog -ldl
echo "Built $lib/lgdlog.so"
# libc's unwinder (Android 11): LLVM's libunwind with its symbols renamed gdu_*, under lgdc.so's own.
tc=$(dirname "$cc"); unw=$(find "$tc/../lib/clang" -path "*aarch64*" -name libunwind.a | head -1)
uobj=$(mktemp -d)
set -- $("$tc/llvm-nm" "$unw" 2>/dev/null | awk '$2 ~ /[TtDdBbRrWw]/ {print $3}' | grep -E '^_Unwind_|^__unw_' | sort -u | sed 's/.*/--redefine-sym=&=gdu&/')
"$tc/llvm-objcopy" "$@" "$unw" "$uobj/libgdunwind.a"
"$cc24" -Wl,-z,max-page-size=16384 -shared -fPIC -O2 -Wall -Wextra -Wl,-soname,lgdc.so -Wl,--version-script,"$here/compat/c.map" \
	-o "$lib/lgdc.so" "$here/compat/c.c" -Wl,--whole-archive "$uobj/libgdunwind.a" -Wl,--no-whole-archive
rm -rf "$uobj"
echo "Built $lib/lgdc.so"
# Vibrator: the legacy module (Android 7 to 10) and the AIDL service (11 and later); both send
# vibrations to the host (native/vibrator).
"$cc24" -Wl,-z,max-page-size=16384 -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -I"$here/aosp-include" \
	-o "$lib/vibrator.gd.so" "$here/vibrator/vibrator_legacy.c" "$here/vibrator/gdvib.c"
cc29=$(dirname "$cc")/aarch64-linux-android29-clang
"$cc29" -Wl,-z,max-page-size=16384 -O2 -Wall -Wextra -Wno-unused-parameter -o "$lib/android.hardware.vibrator-service.gd" \
	"$here/vibrator/vibrator_aidl.c" "$here/vibrator/gdvib.c" -lbinder_ndk -llog -ldl
echo "Built $lib/vibrator.gd.so and $lib/android.hardware.vibrator-service.gd"
# Gralloc 5 for Android 17 guests (native/gralloc5): mapper.gd.so and the allocator service.
"$cc" -Wl,-z,max-page-size=16384 -std=c2x -shared -fPIC -O2 -Wall -Wextra -Wno-unused-parameter -I"$here/aosp-include-17" \
	-o "$lib/mapper.gd.so" "$here/gralloc5/mapper.c"
echo "Built $lib/mapper.gd.so"
"$cc" -Wl,-z,max-page-size=16384 -O2 -Wall -Wextra -Wno-unused-parameter -o "$lib/android.hardware.graphics.allocator-service.gd" \
	"$here/gralloc5/allocator.c" -lbinder_ndk -llog -ldl
echo "Built $lib/android.hardware.graphics.allocator-service.gd"
# The guest's network agent (a Java app installed into the guest's system; guestapp/netagent).
"$here/../guestapp/netagent/build.sh" "$lib" >/dev/null
# Pico TTS engine for Android 7.0 and 7.1 guests (native/pico).
"$here/pico/build.sh" "$lib" >/dev/null
# The fold overlay: device state postures for the window extensions (guestapp/foldoverlay).
"$here/../guestapp/foldoverlay/build.sh" "$lib" >/dev/null
# The guest's input method: host keyboard text and the clipboard (guestapp/input).
"$here/../guestapp/input/build.sh" "$lib" >/dev/null
# TalkBack 5.0.7 from source, the screen reader for Android 7.0 and 7.1 (guestapp/talkback5).
tb=$here/../build/talkback5/TalkBack5.apk
if [ ! -s "$tb" ] || [ "$here/../guestapp/talkback5/build.sh" -nt "$tb" ]; then
	"$here/../guestapp/talkback5/build.sh" "$(dirname "$tb")" >/dev/null 2>&1
fi
cp "$tb" "$lib/"
echo "Built $lib/GuestDroidNet.apk"
for t in gdstub; do
	"$cc" -Wl,-z,max-page-size=16384 -static -O2 -Wall -Wextra -o "$out/$t" "$here/$t"/*.c
	echo "Built $out/$t"
done
