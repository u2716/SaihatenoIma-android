#!/bin/bash
# usage: [APK=out/farthest-chs.apk] deploy.sh [--data] [--font] [--chs] [--run]
#   --data  push Farthest2015.exe + HD/CD/res from the game folder (~1.5 GB, once)
#   --font  push C:\Windows\Fonts\msgothic.ttc as fonts/msgothic.ttc (original glyph shapes)
#   --chs   Chinese patch: Farthest2015_chs.exe, the unpacked chs/ folder (~750 MB, mostly movies)
#           and C:\Windows\Fonts\simhei.ttf; use with APK=out/farthest-chs.apk
#   --run   start the game, wait 40 s, pull winrecomp.log and a screenshot into out/
set -e
export MSYS_NO_PATHCONV=1   # keep /sdcard paths intact under Git Bash
cd "$(dirname "$0")"
ADB="${ADB:-adb}"   # or the SDK's platform-tools/adb; ANDROID_SERIAL picks the device
GAME="${GAME:-}"   # folder of the installed game (Farthest2015.exe, HD/, CD/, res/), needed for --data
CHS_DATA="${CHS_DATA:-../chs}"   # unpacked chs/ folder of the Chinese patch, needed for --chs
PKG=com.winrecomp.farthest; DEST=/sdcard/Android/data/$PKG/files
"$ADB" install -r "${APK:-out/farthest.apk}"
"$ADB" shell mkdir -p $DEST/fonts
for arg in "$@"; do case $arg in
  --data) # directories are made first and filled file by file (adb cannot mkdir under Android/data)
         "$ADB" shell mkdir -p $DEST/HD/CDFiles $DEST/CD $DEST/res; "$ADB" push "$GAME/Farthest2015.exe" $DEST/
         for d in HD HD/CDFiles CD res; do files=$(find "$GAME/$d" -maxdepth 1 -type f); [ -z "$files" ] || "$ADB" push $files $DEST/$d/; done
         "$ADB" shell chmod -R a+rX $DEST/HD $DEST/CD $DEST/res $DEST/Farthest2015.exe;;
  --font) "$ADB" push "C:/Windows/Fonts/msgothic.ttc" $DEST/fonts/msgothic.ttc;;
  --chs) # adb cannot create subdirectories here (secure_mkdirs), so make them first and push file by file
         "$ADB" shell mkdir -p $DEST/chs/cd $DEST/chs/pics
         "$ADB" push ../WinRecomp/local/farthest/Farthest2015_chs.exe $DEST/; "$ADB" push "$CHS_DATA"/*.* $DEST/chs/
         "$ADB" push "$CHS_DATA"/cd/* $DEST/chs/cd/; "$ADB" push "$CHS_DATA"/pics/* $DEST/chs/pics/
         "$ADB" push "C:/Windows/Fonts/simhei.ttf" $DEST/fonts/simhei.ttf
         "$ADB" shell chmod -R a+rX $DEST/chs $DEST/fonts $DEST/Farthest2015_chs.exe;;
  --run) "$ADB" shell am force-stop $PKG; "$ADB" shell am start -n $PKG/android.app.NativeActivity; sleep 40
         "$ADB" pull $DEST/winrecomp.log out/winrecomp.log || true
         "$ADB" exec-out screencap -p > out/screen.png; "$ADB" logcat -d -s WinRecomp DEBUG AndroidRuntime libc > out/logcat.txt || true
         tail -5 out/winrecomp.log || true;;
esac; done
