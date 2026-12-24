package ch.plum.wdrecomp;

import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RadialGradient;
import android.graphics.Shader;
import android.view.View;

import java.util.Random;

/** The launcher's background: misty mountains, an upside-down rainbow and rain, all drawn here (no game artwork). */
final class LandView extends View {
    private static final int W = 1920, H = 1080, DROPS = 150;
    private final Paint rain = new Paint(Paint.ANTI_ALIAS_FLAG), smooth = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final float[] x = new float[DROPS], y = new float[DROPS], z = new float[DROPS];
    private final Random any = new Random();
    private Bitmap land;
    private boolean on, still;
    private float dim;
    private long seed;

    LandView(Context c) {
        super(c);
        rain.setColor(0xffd6e8ee);
        for (int i = 0; i < DROPS; i++) { x[i] = any.nextFloat() * 1.1f; y[i] = any.nextFloat(); z[i] = .35f + any.nextFloat() * .65f; }
    }

    /** Rain falls only while the screen is shown; the picture is let go when it is not (the game needs the memory). */
    void setOn(boolean v) { on = v; if (!v) land = null; invalidate(); }
    /** Standing rain, while the processor is needed for something else. */
    void setStill(boolean v) { if (still != v) { still = v; invalidate(); } }
    /** Darker behind the settings. */
    void setDim(float v) { dim = v; invalidate(); }

    private double rnd() { seed = seed * 16807 % 2147483647L; return seed / 2147483647.0; }

    private static Shader down(float from, float to, int... colors) { return new LinearGradient(0, from, 0, to, colors, null, Shader.TileMode.CLAMP); }

    private void ridge(Canvas c, double base, double amp, int top, int bottom, double rough) {
        double[] p = { base - rnd() * amp, base - rnd() * amp };
        for (int n = 0; n < 9; n++, amp *= rough) {
            double[] q = new double[p.length * 2 - 1];
            for (int i = 0; i < p.length - 1; i++) { q[2 * i] = p[i]; q[2 * i + 1] = (p[i] + p[i + 1]) / 2 + (rnd() - .55) * amp; }
            q[q.length - 1] = p[p.length - 1];
            p = q;
        }
        double min = p[0];
        Path path = new Path();
        path.moveTo(0, H);
        for (int i = 0; i < p.length; i++) { path.lineTo((float) i * W / (p.length - 1), (float) p[i]); min = Math.min(min, p[i]); }
        path.lineTo(W, H);
        path.close();
        Paint f = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.DITHER_FLAG);
        f.setShader(down((float) min, (float) base + 240, top, bottom));
        c.drawPath(path, f);
    }

    private static void fog(Canvas c, int y, int h, int alpha) {
        Paint f = new Paint(Paint.DITHER_FLAG);
        f.setShader(down(y - h, y + h, 0x00b2c6cb, alpha << 24 | 0xb2c6cb, 0x00b2c6cb));
        c.drawRect(0, y - h, W, y + h, f);
    }

    private Bitmap draw(int w, int h) {
        Bitmap b = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        Canvas c = new Canvas(b);
        float k = Math.max((float) w / W, (float) h / H);
        c.translate((w - W * k) / 2, (h - H * k) / 2);
        c.scale(k, k);
        seed = 7;
        Paint f = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.DITHER_FLAG);
        f.setShader(down(0, H, 0xff22343d, 0xff5b7680, 0xffa9bcc0, 0xff7d959c));
        c.drawRect(0, 0, W, H, f);
        c.save();
        c.scale(1, .55f);
        for (int i = 0; i < 70; i++) {
            float bx = (float) (rnd() * W), by = (float) (rnd() * 430), r = (float) (140 + rnd() * 300);
            int col = rnd() < .5 ? 0x121e25 : 0x96aeb6;
            f.setShader(new RadialGradient(bx, by, r, 0x2b000000 | col, col, Shader.TileMode.CLAMP));
            c.drawCircle(bx, by, r, f);
        }
        c.restore();
        Paint bow = new Paint(Paint.ANTI_ALIAS_FLAG);
        bow.setStyle(Paint.Style.STROKE);
        bow.setStrokeWidth(11);
        int[] hues = { 0xd69678, 0xdec482, 0x96c8aa, 0x82b9d7, 0x9696cd };
        for (int i = 0; i < hues.length; i++) {
            float r = 770 - i * 10;
            bow.setColor(0x33000000 | hues[i]);
            c.drawArc(1330 - r, -330 - r, 1330 + r, -330 + r, 24, 132, false, bow);
        }
        ridge(c, 560, 300, 0xff7b939b, 0xff9fb3b8, .52); fog(c, 640, 130, 166);
        ridge(c, 660, 300, 0xff546d76, 0xff849aa0, .52); fog(c, 740, 120, 153);
        ridge(c, 770, 240, 0xff344a53, 0xff5f777e, .5); fog(c, 850, 100, 128);
        ridge(c, 900, 150, 0xff1c2d34, 0xff30434a, .48); fog(c, 960, 70, 71);
        ridge(c, 1010, 90, 0xff0c161a, 0xff070d10, .45);
        // dark towards the left, where the text is
        c.setMatrix(null);
        f.setShader(new LinearGradient(0, 0, w, 0, new int[] { 0xd1060b0e, 0x73060b0e, 0x00060b0e }, new float[] { 0, .45f, .72f }, Shader.TileMode.CLAMP));
        c.drawRect(0, 0, w, h, f);
        return b;
    }

    @Override protected void onDraw(Canvas c) {
        int w = getWidth(), h = getHeight();
        if (!on || w == 0 || h == 0) { c.drawColor(0xff0b1216); return; }
        if (land == null) land = draw(Math.min(w, W), (int) ((long) h * Math.min(w, W) / w));
        c.save();
        c.scale((float) w / land.getWidth(), (float) h / land.getHeight());
        c.drawBitmap(land, 0, 0, smooth);
        c.restore();
        rain.setStrokeWidth(Math.max(1, h / 540f));
        for (int i = 0; i < DROPS; i++) {
            rain.setAlpha((int) (76 * z[i]));
            c.drawLine(x[i] * w, y[i] * h, x[i] * w - .0074f * z[i] * h, (y[i] + .044f * z[i]) * h, rain);
            if (still) continue;
            y[i] += .0204f * z[i];
            x[i] -= .0019f * z[i];
            if (y[i] > 1) { y[i] = -.045f; x[i] = any.nextFloat() * 1.1f; }
        }
        if (dim > 0) c.drawColor((int) (dim * 255) << 24 | 0x060b0e);
        if (!still && ValueAnimator.areAnimatorsEnabled()) postInvalidateDelayed(33);
    }
}
