package lab.iosnative;

import android.graphics.BlendMode;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ColorMatrix;
import android.graphics.ColorMatrixColorFilter;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.graphics.Region;
import android.graphics.RenderEffect;
import android.graphics.RenderNode;
import android.graphics.Shader;

/**
 * Liquid Glass from its backdrop. The lab's SwiftUI brackets the measured result of each glass shape with a `glass` op
 * (its shape, variant, tint, scheme) and an `endGlass` op (ios-browser-lab GlassBackdropMarker.swift); this painter
 * draws the glass from what the frame painted before it instead:
 *
 *   backdrop (the frame up to the glass, a RenderNode) -> edge lens (AGSL, Android 13+) -> Gaussian blur
 *   -> the glass's color matrix -> clipped to the shape, then the tint and the rim.
 *
 * The color matrix is out = o + k * (L + s * (c - L)) per channel (L the Rec. 709 luma, 0-255 sRGB), solved exactly from
 * the two backdrops the iOS reference measured (ios-swiftui/ios-reference/glass/glass-reference.txt: over white and over
 * rgb(0, 122, 255)), so a flat backdrop gives the measured color. What a flat backdrop cannot show (the blur radius, the
 * lens) is NOT YET MEASURED.
 */
final class GlassPainter {
    static final String NO_BACKDROP = "Liquid Glass (drawn as its measured result: a backdrop needs a hardware canvas on Android 12 or later)";

    // {k, o, s}: measured on the iOS reference (solved from regular light: 253 over white, (94, 203, 255) over blue)
    private static final float[] REGULAR_LIGHT = { 0.4327f, 142.7f, 2.06f };
    // measured on the iOS reference (solved from regular dark: 181.5 over white, (1, 134, 255) over blue)
    private static final float[] REGULAR_DARK = { 0.4370f, 69.9f, 2.49f };
    // measured on the iOS reference (solved from clear, both schemes: 255 over white, (21, 150, 255) over blue)
    private static final float[] CLEAR = { 0.8186f, 46.3f, 1.29f };

    private static final float BLUR_SIGMA_REGULAR = 4f;   // points, NOT YET MEASURED
    private static final float BLUR_SIGMA_CLEAR = 1.5f;   // points, NOT YET MEASURED
    private static final float LENS_DEPTH = 10f;          // points of the edge band that bends, NOT YET MEASURED
    // The rim, a hairline (1/3 pt): 215 over white, as black at 0.157 over the glass. measured on the iOS reference
    private static final float RIM_WIDTH = 1f / 3f;
    private static final float RIM_ALPHA = 0.157f;
    private static final float TINT_ALPHA = 0.9f;         // NOT YET MEASURED (a tint covers the glass almost opaquely)

    private static final String LENS =
        "uniform shader content;\n" +
        "uniform float4 box;\n" +       // the shape's bounds in the node's pixels
        "uniform float radius;\n" +     // its corner radius
        "uniform float depth;\n" +      // the band along the edge that bends
        "float sdf(float2 p) {\n" +
        "  float2 c = (box.xy + box.zw) * 0.5;\n" +
        "  float2 h = (box.zw - box.xy) * 0.5 - radius;\n" +
        "  float2 q = abs(p - c) - h;\n" +
        "  return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;\n" +
        "}\n" +
        "half4 main(float2 p) {\n" +
        "  float s = sdf(p);\n" +
        "  if (s > 0.0 || s < -depth) return content.eval(p);\n" +
        "  float2 g = float2(sdf(p + float2(1, 0)) - sdf(p - float2(1, 0)), sdf(p + float2(0, 1)) - sdf(p - float2(0, 1)));\n" +
        "  g = g / max(length(g), 0.0001);\n" +
        "  float t = 1.0 + s / depth;\n" +   // 0 at the band's inner side, 1 at the edge
        "  return content.eval(p + g * (t * t) * depth * 0.6);\n" +   // what is past the edge, bent in
        "}\n";

    static void paint(Canvas c, SwiftUIView.Op o, RenderNode backdrop, float d, int vw, int vh) {
        Path p = new Path(o.path);   // points in the leaf's space -> the view's pixels (the canvas is scale(d) here)
        if (o.transform != null) p.transform(o.transform);
        Matrix px = new Matrix(); px.setScale(d, d);
        p.transform(px);
        RectF b = new RectF();
        p.computeBounds(b, true);
        if (b.isEmpty()) return;

        float sigma = (o.clear ? BLUR_SIGMA_CLEAR : BLUR_SIGMA_REGULAR) * d;
        float depth = Math.min(LENS_DEPTH * d, Math.min(b.width(), b.height()) * 0.35f);
        float m = depth + 3 * sigma + 2;
        float l = (float) Math.floor(Math.max(0, b.left - m)), t = (float) Math.floor(Math.max(0, b.top - m));
        float r = (float) Math.ceil(Math.min(vw, b.right + m)), btm = (float) Math.ceil(Math.min(vh, b.bottom + m));
        if (r <= l || btm <= t) return;

        RenderNode g = new RenderNode("glass");
        g.setPosition((int) l, (int) t, (int) r, (int) btm);
        Canvas gc = g.beginRecording((int) (r - l), (int) (btm - t));
        gc.translate(-l, -t);
        gc.drawRenderNode(backdrop);
        g.endRecording();

        RenderEffect fx = null;
        if (android.os.Build.VERSION.SDK_INT >= 33) {
            android.graphics.RuntimeShader lens = new android.graphics.RuntimeShader(LENS);
            lens.setFloatUniform("box", b.left - l, b.top - t, b.right - l, b.bottom - t);
            lens.setFloatUniform("radius", cornerRadius(p, b));
            lens.setFloatUniform("depth", depth);
            fx = RenderEffect.createRuntimeShaderEffect(lens, "content");
        } else SwiftUIView.report("Liquid Glass edge refraction (needs Android 13)");
        if (sigma > 0.5f) {   // Skia's radius -> sigma is 0.57735 r + 0.5
            float rad = (sigma - 0.5f) / 0.57735f;
            fx = fx == null ? RenderEffect.createBlurEffect(rad, rad, Shader.TileMode.CLAMP)
                            : RenderEffect.createBlurEffect(rad, rad, fx, Shader.TileMode.CLAMP);
        }
        float[] f = o.clear ? CLEAR : o.dark ? REGULAR_DARK : REGULAR_LIGHT;
        ColorMatrixColorFilter cm = new ColorMatrixColorFilter(matrix(f[0], f[1], f[2]));
        fx = fx == null ? RenderEffect.createColorFilterEffect(cm) : RenderEffect.createColorFilterEffect(cm, fx);
        g.setRenderEffect(fx);

        int n = c.save();
        c.scale(1 / d, 1 / d);
        c.clipPath(p);
        c.drawRenderNode(g);
        if (o.tint != null) {
            Paint tp = new Paint(Paint.ANTI_ALIAS_FLAG);
            tp.setColor(o.tint);
            tp.setAlpha(Math.round(Color.alpha(o.tint) * TINT_ALPHA));
            c.drawPath(p, tp);
        }
        Paint rim = new Paint(Paint.ANTI_ALIAS_FLAG);   // the hairline inside the edge: a stroke twice as wide, clipped
        rim.setStyle(Paint.Style.STROKE);
        rim.setStrokeWidth(2 * RIM_WIDTH * d);
        rim.setColor(Color.argb(Math.round(RIM_ALPHA * 255), 0, 0, 0));
        rim.setBlendMode(BlendMode.SRC_OVER);
        c.drawPath(p, rim);
        c.restoreToCount(n);
    }

    /** out = o + k * (L + s * (c - L)), L = 0.2126 R + 0.7152 G + 0.0722 B; alpha unchanged. */
    private static ColorMatrix matrix(float k, float o, float s) {
        float[] w = { 0.2126f, 0.7152f, 0.0722f };
        float[] v = new float[20];
        for (int row = 0; row < 3; row++) {
            for (int col = 0; col < 3; col++) v[row * 5 + col] = k * ((1 - s) * w[col] + (row == col ? s : 0));
            v[row * 5 + 4] = o;
        }
        v[18] = 1;
        return new ColorMatrix(v);
    }

    /** The corner radius of a rounded shape in `b`: the diagonal offset from a corner where the shape begins is
     *  R (1 - 1/sqrt 2). */
    private static float cornerRadius(Path p, RectF b) {
        Region clip = new Region((int) Math.floor(b.left), (int) Math.floor(b.top), (int) Math.ceil(b.right), (int) Math.ceil(b.bottom));
        Region rg = new Region();
        rg.setPath(p, clip);
        float half = Math.min(b.width(), b.height()) / 2;
        for (float off = 0; off < half; off += 0.5f)
            if (rg.contains(Math.round(b.left + off), Math.round(b.top + off))) return Math.min(half, off / 0.29289f);
        return half;
    }
}
