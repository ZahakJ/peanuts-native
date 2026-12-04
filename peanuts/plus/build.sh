#!/bin/sh
# PEANUTS(plus): builds Peanuts Native+ (dev.nxnative.android.peanuts.plus, "Peanuts Native+"): the release APK's build (-PnxApp=peanuts -PnxRelease, the real
# on-device packer from peanuts/scripts/ondevice-stage.sh) with the release's games (android/app/gradle.properties nxGames, peanuts/release-titles.txt) plus the
# profiles the release leaves out, signed with our own key so it installs beside the release. Run from the repository root:
#   nix-shell peanuts/plus/shell.nix --run 'sh peanuts/plus/build.sh'
#   PLUS_WORK   the stage's work dir (default .plus-work, git-ignored through .git/info/exclude); built first when <work>/stage is missing
#   PLUS_STAGE  `all` (or python, tools, zbic) rebuilds that part of the stage first: `tools` after a change to the shader translator's sources (an upstream merge)
#   PLUS_SIGN   the folder with peanutsplus.jks and password.txt (default ~/.config/peanutsplus-signing)
set -eu
REPO=$(cd "$(dirname "$0")/../.." && pwd)
W=${PLUS_WORK:-$REPO/.plus-work}; K=${PLUS_SIGN:-$HOME/.config/peanutsplus-signing}
VERSION=0.1.9-plus142 CODE=145
# The release's games, in its order (its BuildConfig.NX_PROFILES)
REL=$(sed -n 's/^nxGames=//p' "$REPO/android/app/gradle.properties")
# Profiles in dm/games that the release leaves out: Smash Ultimate, Mario Galaxy 1 and 2, Hades II, Celeste, Stardew Valley, Octopath Traveler II, NieR:Automata,
# Splatoon Raiders, Star Fox, Ocarina of Time, Donkey Kong Bananza, Mario Kart World and Fire Emblem Fortune's Weave (Switch 2, experimental: upstream Peanuts Native dropped its Switch 2 profiles in 0.1.9, peanuts/upstream-dropped.txt no longer lists these)
PLUS=01006A800016E000,010099C022B96000,0100FD8022DAA000,0100A00019DE0000,01002B30028F6000,0100E65002BB8000,0100A3501946E000,010056B015FE8000,0400380020056000,0400E88025B1A000,0400486024DEC000,040074A01BF12000,0400C3F00006E000,04007EF01F8AE000
case ",$REL," in *,0400380020056000,*) echo "[RED] the release list has Splatoon Raiders already: drop it from PLUS"; exit 1 ;; esac
if [ -n "${PLUS_STAGE:-}" ] || [ ! -f "$W/stage/lib/libdmsh_xlate.so" ]; then zsh "$REPO/peanuts/scripts/ondevice-stage.sh" "$W" "${PLUS_STAGE:-all}"; fi
[ -f "$K/peanutsplus.jks" ] && [ -f "$K/password.txt" ] || { echo "[RED] no $K/peanutsplus.jks or password.txt"; exit 1; }
NX_SIGN_STORE=$K/peanutsplus.jks NX_SIGN_ALIAS=peanutsplus NX_SIGN_PASS=$(cat "$K/password.txt")
export NX_SIGN_STORE NX_SIGN_ALIAS NX_SIGN_PASS
cd "$REPO/android/app"
./gradlew apk -PnxApp=peanuts -PnxRelease=true -PnxIdSuffix=plus -PnxLabel="Peanuts Native+" -PnxVersion=$VERSION -PnxVersionCode=$CODE \
  -PnxGames=$REL,$PLUS -PnxPackStage="$W/stage" "$@"
ls -l "$REPO/android/app/out/peanuts-native-plus-$VERSION.apk"
