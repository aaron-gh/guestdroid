#!/bin/sh
# Builds gdsup for Android arm64 with the NDK.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
sdk=${ANDROID_HOME:-$HOME/Library/Android/sdk}
ndk=${ANDROID_NDK:-$sdk/ndk/27.3.13750724}
cc=$(ls -d "$ndk"/toolchains/llvm/prebuilt/* | head -1)/bin/aarch64-linux-android31-clang
out=${1:-$here/../../build/bin}
mkdir -p "$out"
"$cc" -Wl,-z,max-page-size=16384 -O2 -g -Wall -Wextra -Wno-unused-parameter -o "$out/gdsup" "$here/gdsup.c" "$here/bpffs.c"
echo "Built $out/gdsup"
