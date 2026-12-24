// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.ColorSpace;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.media.ExifInterface;
import android.os.Build;

import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * Decodes Camera2 ImageFormat.JPEG still captures into the guest provider's
 * [tag=1, timestamp, NV12] wire frame, applying EXIF orientation and software copyRotation.
 */
final class CameraJpeg {
    private static final int HEADER_BYTES = 1 + Long.BYTES;

    private CameraJpeg() {}

    static byte[] decodeToNv12Frame(byte[] jpegBytes, int wireW, int wireH,
                                    int copyRotation, long timestampNs) {
        if (jpegBytes == null || jpegBytes.length == 0 || wireW <= 0 || wireH <= 0
                || ((wireW | wireH) & 1) != 0) return null;
        int exifOrientation = ExifInterface.ORIENTATION_NORMAL;
        try {
            ExifInterface exif = new ExifInterface(new ByteArrayInputStream(jpegBytes));
            exifOrientation = exif.getAttributeInt(ExifInterface.TAG_ORIENTATION, ExifInterface.ORIENTATION_NORMAL);
        } catch (IOException | RuntimeException ignored) {}

        BitmapFactory.Options opts = new BitmapFactory.Options();
        opts.inPreferredConfig = Bitmap.Config.ARGB_8888;
        Bitmap decoded = BitmapFactory.decodeByteArray(jpegBytes, 0, jpegBytes.length, opts);
        if (decoded == null || decoded.getWidth() <= 0 || decoded.getHeight() <= 0) return null;

        int exifDeg = CameraYuv.exifRotationDegrees(exifOrientation);
        boolean flipH = CameraYuv.exifFlipHorizontal(exifOrientation);
        int rot = ((copyRotation % 360) + 360) % 360;
        if (!flipH && exifDeg == 0 && rot == 0 && decoded.getWidth() == wireW && decoded.getHeight() == wireH) {
            try {
                return bitmapToNv12Frame(decoded, timestampNs);
            } finally {
                decoded.recycle();
            }
        }
        Bitmap target = null;
        try {
            target = transform(decoded, wireW, wireH, exifDeg, flipH, rot);
            decoded.recycle();
            decoded = null;
            return bitmapToNv12Frame(target, timestampNs);
        } finally {
            if (target != null) target.recycle();
            if (decoded != null) decoded.recycle();
        }
    }

    private static Bitmap transform(Bitmap src, int wireW, int wireH,
                                    int exifDeg, boolean flipH, int extraDeg) {
        int srcW = src.getWidth(), srcH = src.getHeight();
        Matrix m = new Matrix();
        m.postTranslate(-srcW * 0.5f, -srcH * 0.5f);
        if (flipH) m.postScale(-1f, 1f);
        if (exifDeg != 0) m.postRotate(exifDeg);
        if (extraDeg != 0) m.postRotate(extraDeg);

        int totalDeg = (exifDeg + extraDeg) % 360;
        boolean swapped = (totalDeg == 90 || totalDeg == 270);
        float rotW = swapped ? srcH : srcW;
        float rotH = swapped ? srcW : srcH;
        float scale = Math.max(wireW / rotW, wireH / rotH);
        m.postScale(scale, scale);
        m.postTranslate(wireW * 0.5f, wireH * 0.5f);

        Bitmap dst = Bitmap.createBitmap(wireW, wireH, Bitmap.Config.ARGB_8888);
        dst.setHasAlpha(false);
        Canvas canvas = new Canvas(dst);
        Paint paint = new Paint(Paint.FILTER_BITMAP_FLAG | Paint.DITHER_FLAG);
        canvas.drawBitmap(src, m, paint);
        return dst;
    }

    private static native boolean bitmapToNv12Native(Bitmap bitmap, byte[] dst, int headerBytes);

    // Bitmap.getPixels() converts wide-gamut bitmaps (e.g. Display P3) to sRGB, whereas
    // AndroidBitmap_lockPixels() exposes the stored channels directly. Restrict the native
    // path to sRGB bitmaps so wide-gamut JPEGs keep the exact Java color conversion.
    static boolean isSrgb(Bitmap bitmap) {
        if (Build.VERSION.SDK_INT < 26) return false;
        ColorSpace cs = bitmap.getColorSpace();
        return cs != null && cs.equals(ColorSpace.get(ColorSpace.Named.SRGB));
    }

    private static byte[] bitmapToNv12Frame(Bitmap bitmap, long timestampNs) {
        int w = bitmap.getWidth(), h = bitmap.getHeight();
        byte[] frame = new byte[HEADER_BYTES + w * h * 3 / 2];
        frame[0] = 1;
        ByteBuffer.wrap(frame).order(ByteOrder.LITTLE_ENDIAN).putLong(1, timestampNs);
        if (DisplayLink.LOADED && isSrgb(bitmap)) {
            try {
                if (bitmapToNv12Native(bitmap, frame, HEADER_BYTES)) return frame;
            } catch (UnsatisfiedLinkError ignored) {}
        }
        int[] twoRows = new int[w * 2];
        int yBase = HEADER_BYTES;
        int uvBase = HEADER_BYTES + w * h;
        for (int y = 0; y < h; y += 2) {
            bitmap.getPixels(twoRows, 0, w, 0, y, w, 2);
            CameraYuv.argbRowPairToNv12(twoRows, w, frame, yBase + y * w, uvBase + (y / 2) * w);
        }
        return frame;
    }
}
