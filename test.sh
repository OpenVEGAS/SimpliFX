SDK="$HOME/Library/Android/sdk"
APK="$PWD/build/android-arm64-ndk-30.0.16248370/android-build/build/outputs/apk/release/android-build-release-unsigned.apk"
KEY="$HOME/.android/debug.keystore"
TOOLS="$(dirname "$(find "$SDK/build-tools" -type f -name apksigner -print -quit)")"

# Create the standard debug key if you don't already have one
if [ ! -f "$KEY" ]; then
  mkdir -p "$HOME/.android"
  keytool -genkeypair -keystore "$KEY" -storepass android \
    -alias androiddebugkey -keypass android -keyalg RSA -keysize 2048 \
    -validity 10000 -dname "CN=Android Debug,O=Android,C=US"
fi

"$TOOLS/apksigner" sign --ks "$KEY" --ks-key-alias androiddebugkey \
  --ks-pass pass:android --key-pass pass:android \
  --out "$HOME/Desktop/SimpliFX-debug.apk" "$APK"

"$TOOLS/apksigner" verify "$HOME/Desktop/SimpliFX-debug.apk"
"$SDK/platform-tools/adb" install -r "$HOME/Desktop/SimpliFX-debug.apk"
