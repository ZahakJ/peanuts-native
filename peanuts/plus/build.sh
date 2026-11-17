#!/bin/sh
# PEANUTS(plus): builds Peanuts Native+ (dev.nxnative.android.peanuts.plus, "Peanuts Native+"): the 0.1.3 release APK's build (-PnxApp=peanuts -PnxRelease,
# the real on-device packer from peanuts/scripts/ondevice-stage.sh) with the release's 23 games plus 11 profiles the release leaves out, signed with our own key
# so it installs beside the release. Run from the repository root:  nix-shell peanuts/plus/shell.nix --run 'sh peanuts/plus/build.sh'
#   PLUS_WORK   the stage's work dir (default .plus-work, git-ignored through .git/info/exclude); built first when <work>/stage is missing
#   PLUS_SIGN   the folder with peanutsplus.jks and password.txt (default ~/.config/peanutsplus-signing)
set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
W=${PLUS_WORK:-$REPO/.plus-work}; K=${PLUS_SIGN:-$HOME/.config/peanutsplus-signing}
# The release's games, in its order (its BuildConfig.NX_PROFILES)
REL=01006BB00C6F0000,010055D009F78000,01008CF01BAAC000,010093801237C000,0100000000010000,0100152000022000,010015100B514000,0100ABF008968000,01006F8002326000,0100A6301214E000,01005CA01580E000,01005270232F2000,01003E601E324000,0100BA4026E94000,0100000011D90000,01007EF00011E000,01008DB008C2C000,01001F5010DFA000,0100606026F12000,01002DA013484000,010018E011D92000,010099A00BC1E000,01006B601380E000
# Profiles in dm/games that the release leaves out: Smash Ultimate, Mario Galaxy 1 and 2, 3D World + Bowser's Fury, Hades II, Celeste, Stardew Valley,
# Octopath Traveler I and II, NieR:Automata, Advance Wars 1+2
PLUS=01006A800016E000,010099C022B96000,0100FD8022DAA000,010028600EBDA000,0100A00019DE0000,01002B30028F6000,0100E65002BB8000,010057D006492000,0100A3501946E000,010056B015FE8000,0100300012F2A000
[ -f "$W/stage/lib/libdmsh_xlate.so" ] || zsh "$REPO/peanuts/scripts/ondevice-stage.sh" "$W" all
[ -f "$K/peanutsplus.jks" ] && [ -f "$K/password.txt" ] || { echo "[RED] no $K/peanutsplus.jks or password.txt"; exit 1; }
NX_SIGN_STORE=$K/peanutsplus.jks NX_SIGN_ALIAS=peanutsplus NX_SIGN_PASS=$(cat "$K/password.txt")
export NX_SIGN_STORE NX_SIGN_ALIAS NX_SIGN_PASS
cd "$REPO/android/app"
./gradlew apk -PnxApp=peanuts -PnxRelease=true -PnxIdSuffix=plus -PnxLabel="Peanuts Native+" -PnxVersion=0.1.3-plus12 -PnxVersionCode=15 \
  -PnxGames=$REL,$PLUS -PnxPackStage="$W/stage" "$@"
ls -l "$REPO/android/app/out/peanuts-native-plus-0.1.3-plus12.apk"
