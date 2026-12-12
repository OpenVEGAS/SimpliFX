#!/usr/bin/env bash
set -euo pipefail

usage() {
    echo "Usage: $0 android|ios /path/to/FFmpeg-source [output-prefix]" >&2
    echo "Android requires ANDROID_NDK_ROOT (or ANDROID_NDK_HOME)." >&2
}

if [[ $# -lt 2 || $# -gt 3 ]]; then
    usage
    exit 2
fi

platform=$1
source_dir=$(cd "$2" && pwd)
project_dir=$(cd "$(dirname "$0")/.." && pwd)
prefix=${3:-"$project_dir/build/ffmpeg/$platform-arm64"}
mkdir -p "$prefix"
prefix=$(cd "$prefix" && pwd)
build_dir="$project_dir/build/ffmpeg-build/$platform-arm64"
mkdir -p "$build_dir"
prefix="${prefix%/}"

if [[ ! -x "$source_dir/configure" ]]; then
    echo "No executable configure script found in $source_dir. Use an FFmpeg source checkout or release archive." >&2
    exit 1
fi

configure_args=(
    "--prefix=$prefix"
    --enable-cross-compile
    --enable-static
    --disable-shared
    --disable-programs
    --disable-doc
    --disable-debug
    --disable-autodetect
    --enable-pic
)

case "$platform" in
    android)
        ndk_root=${ANDROID_NDK_ROOT:-${ANDROID_NDK_HOME:-}}
        if [[ -z "$ndk_root" || ! -d "$ndk_root/toolchains/llvm/prebuilt" ]]; then
            echo "Set ANDROID_NDK_ROOT to your Android NDK directory." >&2
            exit 1
        fi
        host_tag=""
        for candidate in darwin-arm64 darwin-x86_64; do
            if [[ -d "$ndk_root/toolchains/llvm/prebuilt/$candidate" ]]; then
                host_tag=$candidate
                break
            fi
        done
        if [[ -z "$host_tag" ]]; then
            echo "Could not find the macOS LLVM toolchain under $ndk_root/toolchains/llvm/prebuilt." >&2
            exit 1
        fi
        api=${ANDROID_API_LEVEL:-23}
        toolchain="$ndk_root/toolchains/llvm/prebuilt/$host_tag"
        cc="$toolchain/bin/aarch64-linux-android${api}-clang"
        cxx="$toolchain/bin/aarch64-linux-android${api}-clang++"
        configure_args+=(
            --target-os=android
            --arch=aarch64
            --cpu=armv8-a
            "--sysroot=$toolchain/sysroot"
            "--cc=$cc"
            "--cxx=$cxx"
            "--ar=$toolchain/bin/llvm-ar"
            "--ranlib=$toolchain/bin/llvm-ranlib"
            "--strip=$toolchain/bin/llvm-strip"
            --extra-cflags=-fPIC
            --extra-ldflags=-fPIC
        )
        ;;
    ios)
        sdk=$(xcrun --sdk iphoneos --show-sdk-path)
        cc=$(xcrun --sdk iphoneos --find clang)
        cxx=$(xcrun --sdk iphoneos --find clang++)
        configure_args+=(
            --target-os=darwin
            --arch=arm64
            "--sysroot=$sdk"
            "--cc=$cc"
            "--cxx=$cxx"
            "--extra-cflags=-arch arm64 -miphoneos-version-min=18.0"
            "--extra-ldflags=-arch arm64 -miphoneos-version-min=18.0"
        )
        ;;
    *)
        usage
        exit 2
        ;;
esac

cd "$build_dir"
"$source_dir/configure" "${configure_args[@]}"
make -j"$(sysctl -n hw.ncpu)"
make install

echo "FFmpeg mobile prefix ready: $prefix"
echo "Use it with: scripts/package-mobile.sh $platform $prefix"
