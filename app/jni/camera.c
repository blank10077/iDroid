// SPDX-License-Identifier: GPL-3.0-or-later

#include <arm_neon.h>
#include <stddef.h>
#include <stdint.h>
#if defined(__ANDROID__) && !defined(IDROID_CAMERA_HOST_TEST)
#include <android/bitmap.h>
#include <jni.h>
#endif

static inline uint8_t clamp_u8_range(int v, int lo, int hi) {
  return (uint8_t)(v < lo ? lo : (v > hi ? hi : v));
}

static inline uint8_t bt601_luma_scalar(int r, int g, int b) {
  return clamp_u8_range(16 + ((16829 * r + 33039 * g + 6416 * b + 32768) >> 16), 16, 235);
}

static inline uint8x16_t neon_bt601_luma16(uint8x16_t r, uint8x16_t g, uint8x16_t b) {
  const uint32x4_t round = vdupq_n_u32(32768);
  const uint16x8_t bias = vdupq_n_u16(16);

  const uint16x8_t rl = vmovl_u8(vget_low_u8(r));
  const uint16x8_t gl = vmovl_u8(vget_low_u8(g));
  const uint16x8_t bl = vmovl_u8(vget_low_u8(b));
  uint32x4_t s0 = vmlal_n_u16(round, vget_low_u16(rl), 16829);
  s0 = vmlal_n_u16(s0, vget_low_u16(gl), 33039);
  s0 = vmlal_n_u16(s0, vget_low_u16(bl), 6416);
  uint32x4_t s1 = vmlal_n_u16(round, vget_high_u16(rl), 16829);
  s1 = vmlal_n_u16(s1, vget_high_u16(gl), 33039);
  s1 = vmlal_n_u16(s1, vget_high_u16(bl), 6416);
  const uint16x8_t yl = vaddq_u16(vcombine_u16(vshrn_n_u32(s0, 16), vshrn_n_u32(s1, 16)), bias);

  const uint16x8_t rh = vmovl_u8(vget_high_u8(r));
  const uint16x8_t gh = vmovl_u8(vget_high_u8(g));
  const uint16x8_t bh = vmovl_u8(vget_high_u8(b));
  uint32x4_t s2 = vmlal_n_u16(round, vget_low_u16(rh), 16829);
  s2 = vmlal_n_u16(s2, vget_low_u16(gh), 33039);
  s2 = vmlal_n_u16(s2, vget_low_u16(bh), 6416);
  uint32x4_t s3 = vmlal_n_u16(round, vget_high_u16(rh), 16829);
  s3 = vmlal_n_u16(s3, vget_high_u16(gh), 33039);
  s3 = vmlal_n_u16(s3, vget_high_u16(bh), 6416);
  const uint16x8_t yh = vaddq_u16(vcombine_u16(vshrn_n_u32(s2, 16), vshrn_n_u32(s3, 16)), bias);

  uint8x16_t y = vcombine_u8(vqmovn_u16(yl), vqmovn_u16(yh));
  y = vmaxq_u8(y, vdupq_n_u8(16));
  return vminq_u8(y, vdupq_n_u8(235));
}

// Converts RGBA_8888 (Android ARGB_8888 in-memory byte order: R, G, B, A) of even dimensions
// into video-range (420v) ITU-R BT.601 NV12, bit-exact with CameraYuv.argbRowPairToNv12.
static void rgba8888_to_nv12_bt601_420v(const uint8_t* rgba, int stride, int w, int h,
                                         uint8_t* y_dst, uint8_t* uv_dst) {
  const int32x4_t sround = vdupq_n_s32(32768);
  const int16x8_t c128 = vdupq_n_s16(128);
  const int16x8_t clo = vdupq_n_s16(16);
  const int16x8_t chi = vdupq_n_s16(240);

  for (int y = 0; y < h; y += 2) {
    const uint8_t* r0 = rgba + (size_t)y * (size_t)stride;
    const uint8_t* r1 = rgba + (size_t)(y + 1) * (size_t)stride;
    uint8_t* dy0 = y_dst + (size_t)y * (size_t)w;
    uint8_t* dy1 = dy0 + w;
    uint8_t* duv = uv_dst + (size_t)(y / 2) * (size_t)w;

    int x = 0;
    for (; x <= w - 16; x += 16) {
      const uint8x16x4_t p0 = vld4q_u8(r0 + (size_t)x * 4);
      const uint8x16x4_t p1 = vld4q_u8(r1 + (size_t)x * 4);
      vst1q_u8(dy0 + x, neon_bt601_luma16(p0.val[0], p0.val[1], p0.val[2]));
      vst1q_u8(dy1 + x, neon_bt601_luma16(p1.val[0], p1.val[1], p1.val[2]));

      const int16x8_t ra = vreinterpretq_s16_u16(
          vrshrq_n_u16(vaddq_u16(vpaddlq_u8(p0.val[0]), vpaddlq_u8(p1.val[0])), 2));
      const int16x8_t ga = vreinterpretq_s16_u16(
          vrshrq_n_u16(vaddq_u16(vpaddlq_u8(p0.val[1]), vpaddlq_u8(p1.val[1])), 2));
      const int16x8_t ba = vreinterpretq_s16_u16(
          vrshrq_n_u16(vaddq_u16(vpaddlq_u8(p0.val[2]), vpaddlq_u8(p1.val[2])), 2));

      int32x4_t cbl = vmlal_n_s16(sround, vget_low_s16(ba), 28784);
      cbl = vmlsl_n_s16(cbl, vget_low_s16(ra), 9714);
      cbl = vmlsl_n_s16(cbl, vget_low_s16(ga), 19070);
      int32x4_t cbh = vmlal_n_s16(sround, vget_high_s16(ba), 28784);
      cbh = vmlsl_n_s16(cbh, vget_high_s16(ra), 9714);
      cbh = vmlsl_n_s16(cbh, vget_high_s16(ga), 19070);
      int16x8_t cb16 = vaddq_s16(vcombine_s16(vshrn_n_s32(cbl, 16), vshrn_n_s32(cbh, 16)), c128);
      cb16 = vminq_s16(vmaxq_s16(cb16, clo), chi);

      int32x4_t crl = vmlal_n_s16(sround, vget_low_s16(ra), 28784);
      crl = vmlsl_n_s16(crl, vget_low_s16(ga), 24103);
      crl = vmlsl_n_s16(crl, vget_low_s16(ba), 4681);
      int32x4_t crh = vmlal_n_s16(sround, vget_high_s16(ra), 28784);
      crh = vmlsl_n_s16(crh, vget_high_s16(ga), 24103);
      crh = vmlsl_n_s16(crh, vget_high_s16(ba), 4681);
      int16x8_t cr16 = vaddq_s16(vcombine_s16(vshrn_n_s32(crl, 16), vshrn_n_s32(crh, 16)), c128);
      cr16 = vminq_s16(vmaxq_s16(cr16, clo), chi);

      const uint8x8x2_t uv = {{vqmovun_s16(cb16), vqmovun_s16(cr16)}};
      vst2_u8(duv + x, uv);
    }

    for (; x < w; x += 2) {
      const uint8_t* p00 = r0 + (size_t)x * 4;
      const uint8_t* p01 = p00 + 4;
      const uint8_t* p10 = r1 + (size_t)x * 4;
      const uint8_t* p11 = p10 + 4;

      dy0[x] = bt601_luma_scalar(p00[0], p00[1], p00[2]);
      dy0[x + 1] = bt601_luma_scalar(p01[0], p01[1], p01[2]);
      dy1[x] = bt601_luma_scalar(p10[0], p10[1], p10[2]);
      dy1[x + 1] = bt601_luma_scalar(p11[0], p11[1], p11[2]);

      const int ra = (p00[0] + p01[0] + p10[0] + p11[0] + 2) >> 2;
      const int ga = (p00[1] + p01[1] + p10[1] + p11[1] + 2) >> 2;
      const int ba = (p00[2] + p01[2] + p10[2] + p11[2] + 2) >> 2;

      const int cb = ((-9714 * ra - 19070 * ga + 28784 * ba + 32768) >> 16) + 128;
      const int cr = ((28784 * ra - 24103 * ga - 4681 * ba + 32768) >> 16) + 128;

      duv[x] = clamp_u8_range(cb, 16, 240);
      duv[x + 1] = clamp_u8_range(cr, 16, 240);
    }
  }
}

#if defined(__ANDROID__) && !defined(IDROID_CAMERA_HOST_TEST)
JNIEXPORT jboolean JNICALL Java_dev_idroid_panel_CameraJpeg_bitmapToNv12Native(
    JNIEnv* env, jclass cls, jobject bitmap, jbyteArray dst, jint headerBytes) {
  (void)cls;
  if (!bitmap || !dst || headerBytes < 0) return JNI_FALSE;
  AndroidBitmapInfo info;
  if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS) return JNI_FALSE;
  if (info.format != ANDROID_BITMAP_FORMAT_RGBA_8888) return JNI_FALSE;
  if (info.width < 2 || info.height < 2 || ((info.width | info.height) & 1) ||
      info.width > 8192 || info.height > 8192 || info.stride < info.width * 4)
    return JNI_FALSE;

  const int w = (int)info.width;
  const int h = (int)info.height;
  const int64_t luma_size = (int64_t)w * (int64_t)h;
  const int64_t need = (int64_t)headerBytes + luma_size + luma_size / 2;
  if ((*env)->GetArrayLength(env, dst) < need) return JNI_FALSE;

  void* pixels = NULL;
  if (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS || !pixels)
    return JNI_FALSE;

  uint8_t* out = (uint8_t*)(*env)->GetPrimitiveArrayCritical(env, dst, NULL);
  if (!out) {
    AndroidBitmap_unlockPixels(env, bitmap);
    return JNI_FALSE;
  }

  rgba8888_to_nv12_bt601_420v((const uint8_t*)pixels, (int)info.stride, w, h,
                               out + headerBytes, out + headerBytes + luma_size);

  (*env)->ReleasePrimitiveArrayCritical(env, dst, out, 0);
  AndroidBitmap_unlockPixels(env, bitmap);
  return JNI_TRUE;
}
#endif
