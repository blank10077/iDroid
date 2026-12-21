#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Standalone CarPlay display encoder. No installation or APK packaging.
set -eu
cd "$(dirname "$0")/.."
out=build/ftvc/idroid-ftvc.dylib
mkdir -p build/ftvc
sdk=${IPHONEOS_SDK:-$(xcrun --sdk iphoneos --show-sdk-path)}
xcrun clang -target arm64e-apple-ios16.0 -isysroot "$sdk" -O2 \
    -dynamiclib -DIDROID_FTVC_ENCODER -fvisibility=hidden \
    -fno-objc-arc -fno-objc-msgsend-selector-stubs \
    -framework Foundation -framework CoreMedia -framework CoreVideo \
    -framework Accelerate -framework CoreFoundation -framework VideoToolbox \
    -Wl,-U,_CMBaseObjectGetDerivedStorage,-U,_CMDerivedObjectCreate \
    -Wl,-install_name,@rpath/idroid-ftvc.dylib guest/camera/encoder.m -o "$out"
