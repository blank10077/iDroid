# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify CameraJpeg color-space gating for native NEON vs Java sRGB fallback."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

STUBS = {
    "android.graphics.ColorSpace": """
        public enum Named { SRGB, DISPLAY_P3 }
        private final Named named;
        private ColorSpace(Named named) { this.named = named; }
        public static ColorSpace get(Named n) { return new ColorSpace(n); }
        @Override public boolean equals(Object o) {
            return o instanceof ColorSpace && ((ColorSpace) o).named == named;
        }
        @Override public int hashCode() { return named.hashCode(); }
    """,
    "android.graphics.Bitmap": """
        public enum Config { ARGB_8888 }
        public int w, h;
        public ColorSpace cs;
        public int getPixelsCalls;
        public Bitmap(int w, int h, ColorSpace cs) { this.w = w; this.h = h; this.cs = cs; }
        public static Bitmap createBitmap(int w, int h, Config c) {
            return new Bitmap(w, h, ColorSpace.get(ColorSpace.Named.SRGB));
        }
        public int getWidth() { return w; }
        public int getHeight() { return h; }
        public ColorSpace getColorSpace() { return cs; }
        public void setHasAlpha(boolean a) {}
        public void recycle() {}
        public void getPixels(int[] p, int off, int stride, int x, int y, int width, int height) {
            ++getPixelsCalls;
        }
    """,
    "android.graphics.BitmapFactory": """
        public static class Options { public Bitmap.Config inPreferredConfig; }
        public static Bitmap nextDecoded;
        public static Bitmap decodeByteArray(byte[] data, int off, int len, Options opts) {
            return nextDecoded;
        }
    """,
    "android.graphics.Canvas": """
        public Canvas(Bitmap b) {}
        public void drawBitmap(Bitmap s, Matrix m, Paint p) {}
    """,
    "android.graphics.Matrix": """
        public boolean postTranslate(float dx, float dy) { return true; }
        public boolean postScale(float sx, float sy) { return true; }
        public boolean postRotate(float deg) { return true; }
    """,
    "android.graphics.Paint": """
        public static final int FILTER_BITMAP_FLAG = 2, DITHER_FLAG = 4;
        public Paint(int flags) {}
    """,
    "android.media.ExifInterface": """
        public static final int ORIENTATION_NORMAL = 1;
        public static final String TAG_ORIENTATION = "Orientation";
        public ExifInterface(java.io.InputStream is) throws java.io.IOException {}
        public int getAttributeInt(String tag, int def) { return def; }
    """,
    "android.os.Build": "public static class VERSION { public static int SDK_INT = 36; }",
    "dev.idroid.panel.DisplayLink": "static boolean LOADED = false;",
    "dev.idroid.panel.CameraYuv": """
        static int argbCalls;
        static int exifRotationDegrees(int o) { return 0; }
        static boolean exifFlipHorizontal(int o) { return false; }
        static void argbRowPairToNv12(int[] rows, int w, byte[] dst, int yOff, int uvOff) {
            ++argbCalls;
        }
    """,
}

DRIVER = """package dev.idroid.panel;

import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.ColorSpace;

public class CameraJpegColorSpaceTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    public static void main(String[] args) {
        Bitmap srgb = new Bitmap(4, 4, ColorSpace.get(ColorSpace.Named.SRGB));
        Bitmap p3 = new Bitmap(4, 4, ColorSpace.get(ColorSpace.Named.DISPLAY_P3));
        Bitmap unknown = new Bitmap(4, 4, null);

        check(CameraJpeg.isSrgb(srgb), "sRGB bitmap must be eligible for native conversion");
        check(!CameraJpeg.isSrgb(p3), "Display P3 bitmap must fall back to Java getPixels() sRGB conversion");
        check(!CameraJpeg.isSrgb(unknown), "null color space must fall back to Java path");

        // Display P3 on no-transform path must use Java getPixels() even when DisplayLink.LOADED is true.
        DisplayLink.LOADED = true;
        BitmapFactory.nextDecoded = p3;
        CameraYuv.argbCalls = 0;
        byte[] frame = CameraJpeg.decodeToNv12Frame(new byte[] {1, 2, 3}, 4, 4, 0, 12345L);
        check(frame != null && frame.length == 9 + 4 * 4 * 3 / 2, "valid NV12 frame for P3 JPEG");
        check(p3.getPixelsCalls == 2 && CameraYuv.argbCalls == 2,
                "Display P3 JPEG must take Java getPixels() fallback without invoking native");

        // Pre-API 26 guard also falls back safely.
        android.os.Build.VERSION.SDK_INT = 25;
        check(!CameraJpeg.isSrgb(srgb), "API < 26 must fall back safely");
        System.out.println("CameraJpegColorSpaceTest: ok");
    }
}
"""


class CameraJpegTest(unittest.TestCase):
    def test_wide_gamut_fallback(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            for qualified, body in STUBS.items():
                package, name = qualified.rsplit(".", 1)
                (folder / (name + ".java")).write_text(
                    f"package {package}; public class {name} {{{body}}}\n")
            (folder / "CameraJpegColorSpaceTest.java").write_text(DRIVER)
            subprocess.run(["javac", "--release", "8", "-Xlint:-options", "-d", tmp,
                            *folder.glob("*.java"), PANEL / "CameraJpeg.java"], check=True)
            subprocess.run(["java", "-cp", tmp, "dev.idroid.panel.CameraJpegColorSpaceTest"], check=True, timeout=15)
