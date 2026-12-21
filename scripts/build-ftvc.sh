#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The standalone library has no constructor. Build the iPhone display
# adapter only when explicitly requested. Neither build installs a file.
set -eu
cd "$(dirname "$0")/.."
case "$#" in
  0) name=idroid-ftvc.dylib ;;
  1) [ "$1" = --integrated ] || { echo "usage: $0 [--integrated]" >&2; exit 2; }
     name=idroid-carplay-encoder.dylib
     set -- guest/carplay/display.m ;;
  *) echo "usage: $0 [--integrated]" >&2; exit 2 ;;
esac
out=build/ftvc/$name
mkdir -p build/ftvc
sdk=${IPHONEOS_SDK:-$(xcrun --sdk iphoneos --show-sdk-path)}
xcrun clang -target arm64e-apple-ios16.0 -isysroot "$sdk" -O2 \
    -dynamiclib -DIDROID_FTVC_ENCODER -fvisibility=hidden \
    -fno-objc-arc -fno-objc-msgsend-selector-stubs \
    -framework Foundation -framework CoreMedia -framework CoreVideo \
    -framework Accelerate -framework CoreFoundation -framework VideoToolbox \
    -Wl,-U,_CMBaseObjectGetDerivedStorage,-U,_CMDerivedObjectCreate \
    -Wl,-install_name,"@rpath/$name" guest/camera/encoder.m "$@" -o "$out"
if [ "$#" -ne 0 ]; then codesign -fs - "$out"; fi
