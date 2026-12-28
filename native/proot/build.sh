#!/bin/sh
# Builds proot and its loader for Android arm64 and installs them into build/proot-libs as
# libproot.so and libproot-loader.so (nativeLibraryDir is the only app path the system allows to execute).
# Sources: third_party/proot and third_party/talloc, see SOURCES.md.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
sdk=${ANDROID_HOME:-$HOME/Library/Android/sdk}
ndk=${ANDROID_NDK:-$sdk/ndk/27.3.13750724}
cmake_bin=$(ls -d "$sdk"/cmake/*/bin 2>/dev/null | sort -V | tail -1)
# As a path of the shell: the colon in Windows' C:/ would split PATH.
[ -z "$cmake_bin" ] || PATH="$(cd "$cmake_bin" && pwd):$PATH"
build="$root/build/proot-arm64"
out="$root/build/proot-libs"
version=$(git -C "$root/third_party/proot" describe --tags --always 2>/dev/null || echo unknown)

# LinDeck's patches to the Termux sources (see patches/), applied once: a patch applied is
# recorded in $build/applied (a dry run can match again after later patches change its context).
mkdir -p "$build/applied"
for p in "$here"/patches/*.patch; do
	n=$(basename "$p")
	[ -f "$build/applied/$n" ] && continue
	if patch -d "$root/third_party/proot" -p1 -N --dry-run -s < "$p" >/dev/null 2>&1; then
		patch -d "$root/third_party/proot" -p1 -N -s < "$p"
		echo "Applied $n"
	fi
	: > "$build/applied/$n"
done

cmake -S "$here" -B "$build" -G Ninja \
	-DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
	-DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-31 \
	-DCMAKE_BUILD_TYPE=Release -DPROOT_VERSION="$version"
cmake --build "$build"

strip=$(ls -d "$ndk"/toolchains/llvm/prebuilt/* | head -1)/bin/llvm-strip
mkdir -p "$out"
"$strip" -o "$out/libproot.so" "$build/libproot.so"
"$strip" -o "$out/libproot-loader.so" "$build/libproot-loader.so"
echo "Installed $out/libproot.so and $out/libproot-loader.so"
