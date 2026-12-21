# CarPlay display encoder prototype

This optional arm64e library reuses the camera encoder's H.264 framing
and ordered VideoToolbox replies for the `ftvc` codec requested by the
CarPlay virtual display on iOS 24B156. The target has no constructor.
The default build still registers the camera's `avc1` encoder only.

Run `scripts/build-ftvc.sh` with Xcode's iPhoneOS SDK to produce
`build/ftvc/idroid-ftvc.dylib`. Set `IPHONEOS_SDK` to an installed SDK
directory to select it explicitly. The script does not install the
library, include it in the APK, or start a display session.

## Integration contract

A display owner with Core Media and VideoToolbox loaded must call
`idroidRegisterFtvcEncoder` from [ftvc.h](ftvc.h) once, providing its own
authorized stream factory. The factory must outlive the encoder. It can
reject a session by returning -1. On success it transfers ownership of
a fresh, connected stream socket and reports the encoder's nominal frame
rate. The same factory can be registered again without adding another
encoder. A different factory is refused.

The stream starts with the width and height handshake used by
[camera mode 8](../camera/README.md#hardware-avc-recording). The
provider must already have selected the encoder endpoint. The current
Android encoder uses 30 fps. The rate is supplied locally and adds no
field to the wire format. Submit frames in order and drain before
releasing the session.

The plugin accepts video-range and full-range bi-planar NV12. It
converts full-range `420f` to the video levels expected by MediaCodec.
A static screen may not produce a second picture for some time. For
supported progressive AVC streams with VUI but no clock, the sample
description supplies a nominal clock with variable frame timing. An
existing clock wins. The source timestamps and durations are preserved.

This branch supplies the encoder only. It has no display owner, transport
provider or device integration. The stock camera endpoint remains
restricted to the camera service. A real CarPlay session requires a
separate authorized display transport and compatible VideoToolbox
interfaces. The host tests do not establish device compatibility.

## Verification

Run `scripts/test-ftvc.sh` on macOS with Command Line Tools. The C test
checks 30 and 60 fps clocks, bit alignment, escaping, truncation, bounds
and unsupported SPS forms. The Objective-C test uses a local socket pair
and stand-ins for private registration and object allocation. It checks
selection of `ftvc` only, stream admission, padded Core Video buffers,
keyframe requests, and Core Media sample timing. No radio, camera or
firmware is needed.
