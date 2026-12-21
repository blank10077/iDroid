// SPDX-License-Identifier: GPL-3.0-or-later
// Private registration and object allocation are stand-ins in this translation
// unit. Exercise the real pixel buffers, format descriptions and sample queue.
#include <assert.h>
#include <dlfcn.h>
static void *testSymbol(void *, const char *);
#define dlsym testSymbol
#define IDROID_FTVC_ENCODER
#import "../../guest/camera/encoder.m"
#undef dlsym

static struct Encoder state;
static typeof(create) *factory;
static int registrations, opens, frames;
static OSStatus emitError;
static int peer = -1;
static unsigned nominal = 30;

// libx264 Baseline, one synthetic 18x16 black frame. Remove the VUI clock
// from the SPS for the handshake and compare against the original below.
static const uint8_t sps[] = {
    0x67,0x42,0xc0,0x0a,0xd9,0x0b,0xe2,0x3c,0x04,0x07,0x89,0x13,0x24};
static const uint8_t timed[] = {
    0x67,0x42,0xc0,0x0a,0xd9,0x0b,0xe2,0x3c,0x04,0x40,0,0,3,0,0x40,0,0,0x0f,3,0xc4,0x89,0x92};
static const uint8_t pps[] = {0x68,0xcb,0x83,0xcb,0x20};
static const uint8_t idr[] = {0x65,0x88,0x84,0x09,0xf2,0x62,0x80,0,0xa1,0x6c,0x9e};

static int openStream(int width, int height, unsigned *fps) {
  ++opens;
  assert(width == 18 && height == 16);
  if (peer < 0) return -1;
  int pair[2];
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
  peer = pair[1];
  *fps = nominal;
  uint32_t sizes[] = {htonl(sizeof sps), htonl(sizeof pps)};
  assert(write(peer, sizes, sizeof sizes) == sizeof sizes);
  assert(write(peer, sps, sizeof sps) == sizeof sps);
  assert(write(peer, pps, sizeof pps) == sizeof pps);
  return pair[0];
}

static int unavailable(int width, int height, unsigned *fps) { return -1; }

static const void *classID(void) { return &state; }
void *CMBaseObjectGetDerivedStorage(CFTypeRef object) {
  assert(object == (CFTypeRef)&state);
  return &state;
}
int CMDerivedObjectCreate(CFAllocatorRef a, const void *table, const void *cls, CFTypeRef *out) {
  assert(cls == classID() && ((const struct Table *)table)->base->storage == sizeof state);
  memset(&state, 0, sizeof state);
  *out = (CFTypeRef)&state;
  return 0;
}

static OSStatus recordFactory(OSType codec, CFDictionaryRef info, typeof(create) *make) {
  assert(codec == 'ftvc' && info && make);
  assert([((NSDictionary *)info)[@"VTIsHardwareAccelerated"] boolValue]);
  assert([((NSDictionary *)info)[@"VTRating"] intValue] == 1000000);
  ++registrations;
  factory = make;
  return 0;
}

static OSStatus attributes(void *session, CFDictionaryRef attrs) {
  NSArray *formats = ((NSDictionary *)attrs)[(id)kCVPixelBufferPixelFormatTypeKey];
  assert(formats.count == 2);
  assert([formats containsObject:@(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)]);
  assert([formats containsObject:@(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)]);
  return 0;
}

static OSStatus sample(void *session, void *source, OSStatus status,
                       VTEncodeInfoFlags flags, CMSampleBufferRef buffer) {
  assert(!status && flags == kVTEncodeInfo_Asynchronous && buffer);
  CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(buffer, false);
  assert(attachments && CFArrayGetCount(attachments) == 1);
  CFDictionaryRef info = CFArrayGetValueAtIndex(attachments, 0);
  assert(CFDictionaryGetValue(info, kCMSampleAttachmentKey_DependsOnOthers) == kCFBooleanFalse);
  assert(CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(buffer), CMTimeMake(frames, 30)) == 0);
  assert(CMTimeCompare(CMSampleBufferGetDuration(buffer), CMTimeMake(1, 30)) == 0);
  CMBlockBufferRef block = CMSampleBufferGetDataBuffer(buffer);
  uint8_t bytes[4 + sizeof idr];
  assert(CMBlockBufferGetDataLength(block) == sizeof bytes);
  assert(!CMBlockBufferCopyDataBytes(block, 0, sizeof bytes, bytes));
  assert(bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 0 && bytes[3] == sizeof idr);
  assert(!memcmp(bytes + 4, idr, sizeof idr));
  ++frames;
  return emitError;
}

static void *testSymbol(void *handle, const char *name) {
  if (!strcmp(name, "VTRegisterVideoEncoderWithInfo")) return recordFactory;
  if (!strcmp(name, "VTVideoEncoderGetClassID")) return classID;
  if (!strcmp(name, "VTEncoderSessionSetPixelBufferAttributes")) return attributes;
  if (!strcmp(name, "VTEncoderSessionEmitEncodedFrame")) return sample;
  return NULL;
}

static void frame(CFTypeRef object, bool full, NSDictionary *options, bool sync) {
  CVPixelBufferRef pixel = NULL;
  OSType format = full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                       : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  NSDictionary *attrs = @{(id)kCVPixelBufferBytesPerRowAlignmentKey: @64};
  assert(!CVPixelBufferCreate(NULL, 18, 16, format, (CFDictionaryRef)attrs, &pixel));
  assert(!CVPixelBufferLockBaseAddress(pixel, 0));
  uint8_t expected[1 + 18 * 24] = {sync};
  size_t offset = 1;
  for (int plane = 0; plane < 2; ++plane) {
    uint8_t *src = CVPixelBufferGetBaseAddressOfPlane(pixel, plane);
    size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, plane);
    assert(stride > 18);
    for (unsigned y = 0; y < (16u >> plane); ++y) {
      memset(src + y * stride, 0xaa, stride);
      for (unsigned x = 0; x < 18; ++x) {
        uint8_t level = (uint8_t)(y * 18 + x + (plane ? frames * 128 : 0));
        src[y * stride + x] = level;
        expected[offset++] = full ? 16 + (level * (plane ? 224 : 219) + 127) / 255 : level;
      }
    }
  }
  CVPixelBufferUnlockBaseAddress(pixel, 0);
  // A repeated SPS, PPS and AUD must not replace the format's timing.
  uint8_t prefix[] = {0, 0, 0, 1};
  uint8_t aud[] = {0, 0, 1, 9, 0x10};
  uint32_t count = htonl(sizeof aud + 3 * sizeof prefix + sizeof sps + sizeof pps + sizeof idr);
  assert(write(peer, &count, sizeof count) == sizeof count);
  assert(write(peer, aud, sizeof aud) == sizeof aud);
  for (NSData *nal in @[[NSData dataWithBytes:sps length:sizeof sps],
                        [NSData dataWithBytes:pps length:sizeof pps],
                        [NSData dataWithBytes:idr length:sizeof idr]]) {
    assert(write(peer, prefix, sizeof prefix) == sizeof prefix);
    assert(write(peer, nal.bytes, nal.length) == (ssize_t)nal.length);
  }
  VTEncodeInfoFlags flags = 0;
  int before = frames;
  assert(!encode(object, NULL, pixel, CMTimeMake(before, 30), CMTimeMake(1, 30),
                 (CFDictionaryRef)options, &flags));
  assert(flags == kVTEncodeInfo_Asynchronous);
  uint8_t wire[sizeof expected];
  assert(transfer(peer, wire, sizeof wire, false) && !memcmp(wire, expected, sizeof wire));
  assert(complete(object, kCMTimeInvalid) == emitError && frames == before + 1);
  CVPixelBufferRelease(pixel);
}

int main(void) {
  @autoreleasepool {
    assert(!factory && !registrations);
    assert(idroidRegisterFtvcEncoder(NULL) == kVTParameterErr);
    assert(!idroidRegisterFtvcEncoder(openStream));
    assert(!idroidRegisterFtvcEncoder(openStream) && registrations == 1);
    assert(idroidRegisterFtvcEncoder(unavailable) == kVTParameterErr && registrations == 1);
    CFTypeRef object = NULL;
    assert(factory(kCMVideoCodecType_H264, NULL, &object) == kVTParameterErr && !object);
    assert(factory(kCMVideoCodecType_HEVC, NULL, &object) == kVTParameterErr && !object);
    assert(!factory('ftvc', NULL, &object));
    assert(start(object, NULL, (CMVideoDimensions){17,16}) == kVTVideoEncoderNotAvailableNowErr);
    assert(start(object, NULL, (CMVideoDimensions){0,16}) == kVTVideoEncoderNotAvailableNowErr);
    assert(start(object, NULL, (CMVideoDimensions){4098,16}) == kVTVideoEncoderNotAvailableNowErr);
    assert(!opens);
    CMVideoDimensions size = {18,16};
    assert(start(object, NULL, size) == kVTVideoEncoderNotAvailableNowErr && opens == 1);
    peer = 0;
    nominal = 0;
    assert(start(object, NULL, size) == kVTVideoEncoderNotAvailableNowErr);
    close(peer);
    nominal = 30;
    assert(!start(object, NULL, size));
    uint32_t dimensions[2];
    assert(transfer(peer, dimensions, sizeof dimensions, false));
    assert(ntohl(dimensions[0]) == 18 && ntohl(dimensions[1]) == 16);
    const uint8_t *bytes;
    size_t length;
    assert(!CMVideoFormatDescriptionGetH264ParameterSetAtIndex(state.format, 0, &bytes, &length, NULL, NULL));
    assert(length == sizeof timed && !memcmp(bytes, timed, length));
    assert(!CMVideoFormatDescriptionGetH264ParameterSetAtIndex(state.format, 1, &bytes, &length, NULL, NULL));
    assert(length == sizeof pps && !memcmp(bytes, pps, length));
    CVPixelBufferRef bgra = NULL;
    assert(!CVPixelBufferCreate(NULL, 18, 16, kCVPixelFormatType_32BGRA, NULL, &bgra));
    assert(!sendPixel(&state, bgra, false));
    CVPixelBufferRelease(bgra);
    uint8_t onlyAud[] = {0, 0, 1, 9, 0x10};
    assert(!accessUnit(onlyAud, sizeof onlyAud));
    frame(object, true, @{@"UserFrameType": @3}, true);
    frame(object, true, @{@"SetDPB": @1}, true);
    frame(object, false, nil, false);
    frame(object, false, @{(id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES}, true);
    emitError = kVTVideoEncoderMalfunctionErr;
    frame(object, true, nil, false);
    assert(complete(object, kCMTimeInvalid) == emitError);
    finalize(object);
    close(peer);
    puts("ftvc: registration, negotiation, 420f/420v, sample timing and keyframes passed");
  }
  return 0;
}
