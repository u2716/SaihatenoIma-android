#!/bin/bash
# Builds out/farthest.apk (arm64-v8a, debug-signed). Needs the Android SDK (NDK 28.2.13676358, build-tools 36.0.0,
# platform android-36, cmake 3.22.1) at $ANDROID_SDK_ROOT (or $ANDROID_HOME) and JDK 17 at $JAVA_HOME.
# Run from Git Bash on Windows; on Linux/macOS drop the .exe/.bat suffixes below.
set -e
cd "$(dirname "$0")"
SDK="${ANDROID_SDK_ROOT:-${ANDROID_HOME:?set ANDROID_SDK_ROOT to the Android SDK}}"
NDK="$SDK/ndk/28.2.13676358"; BT="$SDK/build-tools/36.0.0"; PLATFORM="$SDK/platforms/android-36/android.jar"
CMAKE="$SDK/cmake/3.22.1/bin/cmake.exe"; NINJA="$SDK/cmake/3.22.1/bin/ninja.exe"
JDK="${JAVA_HOME:?set JAVA_HOME to a JDK 17}"
# CHS=1 builds the Chinese-patch flavour (out/farthest-chs[-abi].apk, same package).
ABI="${ABI:-arm64-v8a}"; SUFFIX=; [ "$CHS" = 1 ] && SUFFIX=-chs; [ "$ABI" = arm64-v8a ] || SUFFIX=$SUFFIX-$ABI
BUILD=build$SUFFIX; OUT=out/farthest$SUFFIX.apk; CHS_FLAG=OFF; [ "$CHS" = 1 ] && CHS_FLAG=ON
mkdir -p out
"$CMAKE" -S . -B $BUILD -G Ninja -DCMAKE_MAKE_PROGRAM="$NINJA" -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=$ABI -DANDROID_PLATFORM=android-26 -DCMAKE_BUILD_TYPE=Release -DWR_SOFT_FP=ON -DFARTHEST_CHS=$CHS_FLAG > out/cmake.log
"$CMAKE" --build $BUILD --target farthest > out/build.log 2>&1 || { grep -E "error" -A3 out/build.log | head -40; exit 1; }
rm -rf out/stage out/res.zip out/unsigned.apk out/aligned.apk; mkdir -p out/stage/lib/$ABI
"$NDK/toolchains/llvm/prebuilt/windows-x86_64/bin/llvm-strip.exe" -o out/stage/lib/$ABI/libfarthest.so $BUILD/libfarthest.so
"$BT/aapt2.exe" compile --dir res -o out/res.zip
"$BT/aapt2.exe" link -o out/unsigned.apk -I "$PLATFORM" --manifest AndroidManifest.xml out/res.zip
rm -rf out/classes out/dex; mkdir -p out/classes out/dex
"$JDK/bin/javac.exe" -encoding UTF-8 -source 11 -target 11 -nowarn -classpath "$PLATFORM" -d out/classes $(find java -name "*.java") 2>&1 | grep -v "bootstrap classpath|^1 warning|source value 11|target value 11|To suppress warnings" || true
"$BT/d8.bat" --release --min-api 26 --lib "$PLATFORM" --output out/dex $(find out/classes -name "*.class")
(cd out/stage && "$JDK/bin/jar.exe" uf ../unsigned.apk lib/$ABI/libfarthest.so)
(cd out/dex && "$JDK/bin/jar.exe" uf ../unsigned.apk classes.dex)
"$BT/zipalign.exe" -f -p 4 out/unsigned.apk out/aligned.apk
KS="$HOME/.android-winrecomp-debug.keystore"
[ -f "$KS" ] || "$JDK/bin/keytool.exe" -genkeypair -keystore "$KS" -storepass android -keypass android -alias debug -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=WinRecomp Debug" >/dev/null 2>&1
"$BT/apksigner.bat" sign --ks "$KS" --ks-pass pass:android --key-pass pass:android --out $OUT out/aligned.apk
ls -la $OUT
