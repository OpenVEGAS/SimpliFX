#!/usr/bin/env bash
set -euo pipefail
umask 077

project_dir=$(cd "$(dirname "$0")" && pwd)
signing_dir="$project_dir/build/release-signing"
keystore="$signing_dir/simplifx-release.jks"
alias_name="simplifx-release"
default_output="$project_dir/build/release/SimpliFX-android-arm64.apk"

usage() {
    echo "Usage: $0 [unsigned.apk] [signed.apk]" >&2
    echo "Or set ANDROID_SDK_ROOT and SIMPLIFX_KEY_PASSWORD in the environment." >&2
}

if [[ $# -gt 2 ]]; then
    usage
    exit 2
fi

unsigned_apk=${1:-}
signed_apk=${2:-$default_output}
if [[ -z "$unsigned_apk" ]]; then
    shopt -s nullglob
    apk_candidates=("$project_dir"/build/android-arm64-ndk-*/android-build/build/outputs/apk/release/android-build-release-unsigned.apk)
    shopt -u nullglob
    if [[ ${#apk_candidates[@]} -eq 0 ]]; then
        echo "No unsigned Android release APK found. Build the Android apk target first or pass its path." >&2
        exit 1
    fi
    unsigned_apk=${apk_candidates[0]}
    for candidate in "${apk_candidates[@]:1}"; do
        if [[ "$candidate" -nt "$unsigned_apk" ]]; then unsigned_apk=$candidate; fi
    done
fi
if [[ ! -f "$unsigned_apk" ]]; then
    echo "Unsigned APK not found: $unsigned_apk" >&2
    exit 1
fi
unsigned_apk=$(cd "$(dirname "$unsigned_apk")" && pwd)/$(basename "$unsigned_apk")
if [[ "$unsigned_apk" == "$signed_apk" ]]; then
    echo "The signed output must be a different file from the unsigned input." >&2
    exit 1
fi

sdk_root=${ANDROID_SDK_ROOT:-${ANDROID_HOME:-}}
if [[ -z "$sdk_root" ]]; then
    if [[ -d "$HOME/Library/Android/sdk" ]]; then
        sdk_root="$HOME/Library/Android/sdk"
    elif [[ -d "$HOME/Android/Sdk" ]]; then
        sdk_root="$HOME/Android/Sdk"
    fi
fi
if [[ -z "$sdk_root" || ! -d "$sdk_root/build-tools" ]]; then
    echo "Android SDK build-tools not found. Set ANDROID_SDK_ROOT to your SDK directory." >&2
    exit 1
fi

apksigner=${APKSIGNER:-}
if [[ -z "$apksigner" ]]; then
    for candidate in "$sdk_root"/build-tools/*/apksigner; do
        if [[ -x "$candidate" && ( -z "$apksigner" || "$candidate" > "$apksigner" ) ]]; then
            apksigner=$candidate
        fi
    done
fi
if [[ -z "$apksigner" || ! -x "$apksigner" ]]; then
    echo "Could not find apksigner under $sdk_root/build-tools. Set APKSIGNER to its path." >&2
    exit 1
fi
if ! command -v keytool >/dev/null 2>&1; then
    echo "keytool was not found. Install a JDK and make keytool available on PATH." >&2
    exit 1
fi

mkdir -p "$signing_dir" "$(dirname "$signed_apk")"
if [[ -z "${SIMPLIFX_KEY_PASSWORD:-}" ]]; then
    read -rsp "Release keystore password: " SIMPLIFX_KEY_PASSWORD
    echo
    if [[ ! -f "$keystore" ]]; then
        read -rsp "Confirm new keystore password: " confirm_password
        echo
        if [[ "$SIMPLIFX_KEY_PASSWORD" != "$confirm_password" ]]; then
            echo "Passwords did not match." >&2
            exit 1
        fi
    fi
fi
if [[ ${#SIMPLIFX_KEY_PASSWORD} -lt 8 ]]; then
    echo "Use a keystore password with at least 8 characters." >&2
    exit 1
fi
export SIMPLIFX_KEY_PASSWORD

if [[ ! -f "$keystore" ]]; then
    echo "Creating a local release signing key at $keystore"
    echo "Keep this key safe: future APK updates must be signed with the same key."
    keytool -genkeypair -noprompt -keystore "$keystore" -storetype JKS \
        -storepass:env SIMPLIFX_KEY_PASSWORD -keypass:env SIMPLIFX_KEY_PASSWORD \
        -alias "$alias_name" -keyalg RSA -keysize 3072 -validity 10000 \
        -dname "CN=SimpliFX Release, O=SimpliFX, C=US"
    chmod 600 "$keystore"
fi

temporary_dir=$(mktemp -d "$(dirname "$signed_apk")/.release-sign.XXXXXX")
trap 'rm -rf "$temporary_dir"' EXIT
temporary_apk="$temporary_dir/SimpliFX-signed.apk"
"$apksigner" sign --ks "$keystore" --ks-key-alias "$alias_name" \
    --ks-pass env:SIMPLIFX_KEY_PASSWORD --key-pass env:SIMPLIFX_KEY_PASSWORD \
    --out "$temporary_apk" "$unsigned_apk"
"$apksigner" verify --verbose "$temporary_apk"
mv -f "$temporary_apk" "$signed_apk"
echo "Signed APK ready: $signed_apk"
