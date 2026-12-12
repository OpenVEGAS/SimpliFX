#!/usr/bin/env bash
set -euo pipefail

usage() {
    echo "Usage: $0 android|ios /path/to/target-compiled-ffmpeg" >&2
    echo "Set QT_ROOT to the Qt 6.12.1 installation root if it is not ~/Qt/6.12.1." >&2
}

if [[ $# -ne 2 ]]; then
    usage
    exit 2
fi

platform=$1
ffmpeg_root=$(cd "$2" && pwd)
project_dir=$(cd "$(dirname "$0")/.." && pwd)
cd "$project_dir"
qt_root=${QT_ROOT:-"${HOME}/Qt/6.12.1"}

case "$platform" in
    android)
        qt_dir="$qt_root/android_arm64_v8a"
        build_dir=""
        generator="Ninja"
        ;;
    ios)
        qt_dir="$qt_root/ios"
        build_dir="$project_dir/build/ios-arm64"
        generator="Xcode"
        ;;
    *)
        usage
        exit 2
        ;;
esac

qt_cmake="$qt_dir/bin/qt-cmake"
if [[ ! -x "$qt_cmake" ]]; then
    echo "Qt for $platform was not found at $qt_dir. Install the Qt 6.12.1 $platform component." >&2
    exit 1
fi

if [[ "$platform" == "android" ]]; then
    ANDROID_SDK_ROOT=${ANDROID_SDK_ROOT:-${ANDROID_HOME:-"${HOME}/Library/Android/sdk"}}
    if [[ ! -d "$ANDROID_SDK_ROOT" ]]; then
        echo "Android SDK not found at $ANDROID_SDK_ROOT. Set ANDROID_SDK_ROOT to its directory." >&2
        exit 1
    fi

    candidate_ndk=${ANDROID_NDK_ROOT:-${ANDROID_NDK_HOME:-}}
    if [[ ! -f "$candidate_ndk/build/cmake/android.toolchain.cmake" ]]; then
        candidate_ndk=""
        for ndk_dir in "$ANDROID_SDK_ROOT"/ndk/*; do
            if [[ -f "$ndk_dir/build/cmake/android.toolchain.cmake" ]]; then
                candidate_ndk=$ndk_dir
            fi
        done
    fi
    if [[ -z "$candidate_ndk" ]]; then
        echo "No valid Android NDK found under $ANDROID_SDK_ROOT/ndk. Set ANDROID_NDK_ROOT to an installed NDK directory." >&2
        exit 1
    fi
    ANDROID_NDK_ROOT=$(cd "$candidate_ndk" && pwd)

    ndk_host_tag=""
    for candidate in darwin-arm64 darwin-x86_64; do
        if [[ -x "$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/$candidate/bin/llvm-nm" ]]; then
            ndk_host_tag=$candidate
            break
        fi
    done
    qt_multimedia="$qt_dir/lib/libQt6Multimedia_arm64-v8a.so"
    ndk_libcxx="$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/$ndk_host_tag/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so"
    if [[ -z "$ndk_host_tag" || ! -f "$ndk_libcxx" ]]; then
        echo "Could not locate the Android libc++ runtime under $ANDROID_NDK_ROOT." >&2
        exit 1
    fi
    if [[ -f "$qt_multimedia" ]] \
        && "$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/$ndk_host_tag/bin/llvm-nm" -D --undefined-only "$qt_multimedia" | grep '__hash_memory' >/dev/null \
        && ! "$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/$ndk_host_tag/bin/llvm-nm" -D --defined-only "$ndk_libcxx" | grep '__hash_memory' >/dev/null; then
        echo "The NDK $ANDROID_NDK_ROOT does not provide a libc++ symbol required by this Qt 6.12.1 Multimedia binary (__hash_memory)." >&2
        echo "Install an NDK compatible with this Qt kit (Qt 6.12 command-line docs currently show 30.0.16248370), then set ANDROID_NDK_ROOT to it." >&2
        echo "Rebuild the FFmpeg prefix with the same NDK for consistency." >&2
        exit 1
    fi
    build_dir="$project_dir/build/android-arm64-ndk-$(basename "$ANDROID_NDK_ROOT")"

    ninja_path=$(command -v ninja || true)
    if [[ -z "$ninja_path" ]]; then
        for candidate in "$qt_root/../Tools/Ninja/ninja" "${HOME}/Qt/Tools/Ninja/ninja"; do
            if [[ -x "$candidate" ]]; then
                ninja_path=$candidate
                break
            fi
        done
    fi
    if [[ -z "$ninja_path" ]]; then
        echo "Ninja was not found. Install it with 'brew install ninja' or install Qt's Ninja tool." >&2
        exit 1
    fi
    export ANDROID_SDK_ROOT ANDROID_NDK_ROOT
    echo "Using Android NDK: $ANDROID_NDK_ROOT"
    echo "Using Ninja: $ninja_path"
fi

cmake_args=(
    -S "$project_dir" -B "$build_dir" -G "$generator"
    -DCMAKE_BUILD_TYPE=Release
    "-DSIMPLIFX_FFMPEG_ROOT=$ffmpeg_root"
)
signalsmith_source="$project_dir/build/_deps/signalsmith-linear-src"
if [[ -f "$signalsmith_source/CMakeLists.txt" ]]; then
    cmake_args+=("-DFETCHCONTENT_SOURCE_DIR_SIGNALSMITH-LINEAR=$signalsmith_source")
fi
if [[ "$platform" == "android" ]]; then
    cmake_args+=(
        "-DANDROID_SDK_ROOT=$ANDROID_SDK_ROOT"
        "-DANDROID_NDK_ROOT=$ANDROID_NDK_ROOT"
        "-DCMAKE_MAKE_PROGRAM=$ninja_path"
    )
fi

"$qt_cmake" "${cmake_args[@]}"
cmake --build "$build_dir" --parallel

if [[ "$platform" == "ios" ]]; then
    echo "Built the iOS Xcode project at $build_dir/SimpliFX.xcodeproj. Select signing and create an IPA in Xcode when ready."
else
    cmake --build "$build_dir" --target apk --parallel
    echo "Built the Android arm64 package in $build_dir. Use Qt's Android deployment output to install or sign it."
fi
