#!/bin/sh
# Builds e621browser.3dsx and e621browser.cia.
# Run from devkitPro's MSYS2 shell, or from any bash on Windows (it finds devkitPro itself).
# (A plain script instead of the devkitPro template Makefile, because make breaks on the space in "3ds Ports".)
set -e
cd "$(dirname "$0")"

DKP="${DEVKITPRO:-/opt/devkitpro}"
[ -d "$DKP/libctru" ] || DKP=/c/devkitPro
case "$DKP" in /opt/*) [ -d "$DKP/libctru" ] || DKP=/c/devkitPro ;; esac
CC="$DKP/devkitARM/bin/arm-none-eabi-gcc"
MAKEROM="${MAKEROM:-/e/AI/claude/3dsDoom/tools/makerom/makerom.exe}"
BANNERTOOL="${BANNERTOOL:-/e/AI/claude/3dsDoom/tools/bannertool/windows-x86_64/bannertool.exe}"
NAME=e621browser
mkdir -p build cia

mkdir -p romfs
# CA certificates for verifying e621's TLS certificates (Mozilla bundle shipped with Git for Windows)
[ -f romfs/cacert.pem ] || cp "${CA_BUNDLE:-/mingw64/etc/ssl/certs/ca-bundle.crt}" romfs/cacert.pem

# Libraries: devkitPro packages 3ds-curl 3ds-mbedtls 3ds-jansson 3ds-libjpeg-turbo 3ds-libpng 3ds-zlib
PL="$DKP/portlibs/3ds"
ARCH="-march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft"
VERSION=$(tr -d ' \r\n' < VERSION)   # e.g. 1.1.0; the GitHub release tag is v$VERSION
IFS=. read -r V_MAJ V_MIN V_MIC <<< "$VERSION"
"$CC" $ARCH -O2 -DAPP_VERSION="\"$VERSION\"" -DUPDATE_REPO="\"ronokopl/e621Browser-3DS\"" -Wall -Wno-format-truncation -mword-relocations -ffunction-sections -D__3DS__ \
	-I"$DKP/libctru/include" -I"$PL/include" -DCURL_STATICLIB source/*.c source/helix/*.c \
	-specs=3dsx.specs -Wl,--gc-sections -L"$PL/lib" -L"$DKP/libctru/lib" \
	-lcitro2d -lcitro3d -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -ljansson -lturbojpeg -lpng16 -lz -lctru -lm \
	-o build/$NAME.elf

"$BANNERTOOL" makesmdh -s "e621 Browser" -l "Browse e621.net on your 3DS" -p "Homebrew" \
	-i assets/icon.png -o cia/icon.smdh
# 3D banner if tools/gen_banner3d.py has produced cia/banner.cgfx (needs Blender), else the flat banner.png
if [ -f cia/banner.cgfx ]; then BANNER_PIC="-ci cia/banner.cgfx"; else BANNER_PIC="-i assets/banner.png"; fi
"$BANNERTOOL" makebanner $BANNER_PIC -a assets/banner.wav -o cia/banner.bnr

"$DKP/tools/bin/3dsxtool" build/$NAME.elf $NAME.3dsx --smdh=cia/icon.smdh --romfs=romfs
"$MAKEROM" -f cia -o $NAME.cia -elf build/$NAME.elf -rsf cia/app.rsf \
	-icon cia/icon.smdh -banner cia/banner.bnr -exefslogo -target t -major $V_MAJ -minor $V_MIN -micro $V_MIC

echo "Built $NAME.cia and $NAME.3dsx"
