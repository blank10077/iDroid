// SPDX-License-Identifier: GPL-3.0-or-later
// Verify the arm64 NEON RGBA_8888 -> BT.601 420v NV12 converter is bit-exact
// against the scalar reference across aligned, unaligned, padded, and extremal inputs.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define IDROID_CAMERA_HOST_TEST 1
#include "../../app/jni/camera.c"

static uint8_t* samples(size_t size, int seed) {
  uint8_t* p = malloc(size);
  assert(p);
  for (size_t i = 0; i < size; i++) p[i] = (uint8_t)(i * 43 + i / 5 + seed);
  return p;
}

int main(void) {
  const int rgba_sizes[][3] = {
      {2, 2, 0}, {4, 4, 12}, {16, 2, 0}, {18, 4, 8},
      {32, 6, 4}, {34, 10, 16}, {640, 480, 24}, {1920, 1080, 0},
  };
  for (size_t s = 0; s < sizeof rgba_sizes / sizeof rgba_sizes[0]; ++s) {
    const int w = rgba_sizes[s][0], h = rgba_sizes[s][1], pad = rgba_sizes[s][2];
    const int stride = w * 4 + pad;
    uint8_t* rgba = samples((size_t)h * (size_t)stride, (int)(s * 17 + 3));
    if (w >= 2 && h >= 2) {
      const uint8_t extremes[8][4] = {
          {0, 0, 0, 255}, {255, 255, 255, 255}, {255, 0, 0, 255}, {0, 255, 0, 255},
          {0, 0, 255, 255}, {255, 255, 0, 255}, {0, 255, 255, 255}, {255, 0, 255, 255},
      };
      for (int x = 0; x < w && x < 4; ++x) {
        memcpy(rgba + (size_t)x * 4, extremes[x], 4);
        memcpy(rgba + (size_t)stride + (size_t)x * 4, extremes[x + 4], 4);
      }
    }
    const size_t y_size = (size_t)w * (size_t)h;
    const size_t uv_size = y_size / 2;
    uint8_t* got = malloc(y_size + uv_size);
    uint8_t* want = malloc(y_size + uv_size);
    assert(got && want);
    rgba8888_to_nv12_bt601_420v(rgba, stride, w, h, got, got + y_size);
    for (int y = 0; y < h; y += 2) {
      const uint8_t* r0 = rgba + (size_t)y * (size_t)stride;
      const uint8_t* r1 = rgba + (size_t)(y + 1) * (size_t)stride;
      uint8_t* wy0 = want + (size_t)y * (size_t)w;
      uint8_t* wy1 = wy0 + w;
      uint8_t* wuv = want + y_size + (size_t)(y / 2) * (size_t)w;
      for (int x = 0; x < w; x += 2) {
        const uint8_t* p00 = r0 + (size_t)x * 4;
        const uint8_t* p01 = p00 + 4;
        const uint8_t* p10 = r1 + (size_t)x * 4;
        const uint8_t* p11 = p10 + 4;
        wy0[x] = bt601_luma_scalar(p00[0], p00[1], p00[2]);
        wy0[x + 1] = bt601_luma_scalar(p01[0], p01[1], p01[2]);
        wy1[x] = bt601_luma_scalar(p10[0], p10[1], p10[2]);
        wy1[x + 1] = bt601_luma_scalar(p11[0], p11[1], p11[2]);
        int ra = (p00[0] + p01[0] + p10[0] + p11[0] + 2) >> 2;
        int ga = (p00[1] + p01[1] + p10[1] + p11[1] + 2) >> 2;
        int ba = (p00[2] + p01[2] + p10[2] + p11[2] + 2) >> 2;
        int cb = ((-9714 * ra - 19070 * ga + 28784 * ba + 32768) >> 16) + 128;
        int cr = ((28784 * ra - 24103 * ga - 4681 * ba + 32768) >> 16) + 128;
        wuv[x] = clamp_u8_range(cb, 16, 240);
        wuv[x + 1] = clamp_u8_range(cr, 16, 240);
      }
    }
    assert(!memcmp(got, want, y_size + uv_size));
    free(got);
    free(want);
    free(rgba);
  }
  puts("CameraJpeg RGBA->NV12 NEON: bit-exact across sizes, padding and extremes");
}
