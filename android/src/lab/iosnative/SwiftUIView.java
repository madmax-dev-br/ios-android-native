package lab.iosnative;

import android.content.Context;
import android.content.res.Configuration;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.BlendMode;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ColorMatrix;
import android.graphics.ColorMatrixColorFilter;
import android.graphics.DashPathEffect;
import android.graphics.LinearGradient;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RadialGradient;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.RenderNode;
import android.graphics.Shader;
import android.graphics.SweepGradient;
import android.graphics.Typeface;
import android.text.Editable;
import android.text.InputType;
import android.text.Selection;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import android.view.View;
import android.view.WindowInsets;

import org.json.JSONArray;
import org.json.JSONObject;

import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * The screen of a SwiftUI app: the Android side of native/jni.c's embedder for the open SwiftUI's host
 * (swiftui_host_*). It answers text measurement with the platform's fonts, reports its size, density and safe area as
 * the surface, paints each frame's op stream (the ios-browser-lab's canvas-painter.mjs format) on a Canvas, and sends
 * touches as pointer events. What it cannot paint is named once in the console, never drawn as something else.
 */
public final class SwiftUIView extends View {
    static native void nativeEvent(int kind, double[] v);
    static native void nativeClose();
    static native void nativeText(int id, int kind, int selStart, int selEnd, byte[] utf8);

    /** The activity that shows the view and keeps the console. */
    interface Host { void showSwiftUI(SwiftUIView v); void log(String s); }
    static volatile Host host;
    static volatile Context context;

    private static final Object lock = new Object();
    private static SwiftUIView active;   // guarded by lock
    private static volatile boolean closed;
    private static final Set<String> reported = new LinkedHashSet<>();

    private volatile Frame frame;
    private int pointer = -1;

    SwiftUIView(Context c) { super(c); setFocusable(true); setFocusableInTouchMode(true); }

    /** A new run: no view yet, nothing reported. */
    static void reset() { synchronized (lock) { active = null; } closed = false; synchronized (reported) { reported.clear(); } }
    /** The user left the app's screen: the guest gets quit at its next event. */
    static void close() { closed = true; nativeClose(); }

    // ---------------- fonts ----------------
    static final class Font { Typeface face; float size; double[] metrics; }
    private static final Map<String, Font> fonts = new HashMap<>();
    private static final Paint measurePaint = new Paint(Paint.ANTI_ALIAS_FLAG);

    /** spec: "<weight> <normal|italic> <size> <family>" (swiftui_host_measure_text) */
    static Font font(String spec) {
        synchronized (fonts) {
            Font f = fonts.get(spec);
            if (f != null) return f;
            String[] p = spec.split(" ", 4);
            int weight = Math.max(1, Math.min(1000, (int) Math.round(Double.parseDouble(p[0]))));
            boolean italic = p[1].equals("italic");
            String family = p.length > 3 ? p[3] : "system";
            Typeface base = family.equals("system-serif") ? Typeface.SERIF
                    : family.equals("system-monospaced") ? Typeface.MONOSPACE : Typeface.DEFAULT;
            if (family.startsWith("custom:")) report("custom font " + family.substring(7) + " (drawn with the platform's sans-serif)");
            else if (family.equals("system-rounded")) report("rounded system font (drawn with the platform's sans-serif)");
            f = new Font();
            f.face = Typeface.create(base, weight, italic);
            f.size = Float.parseFloat(p[2]);
            if (fonts.size() > 512) fonts.clear();
            fonts.put(spec, f);
            return f;
        }
    }

    static double measure(byte[] spec, byte[] text) {
        Font f = font(new String(spec, StandardCharsets.UTF_8));
        synchronized (measurePaint) {
            measurePaint.setTypeface(f.face);
            measurePaint.setTextSize(f.size);
            measurePaint.setLetterSpacing(0);
            return measurePaint.measureText(new String(text, StandardCharsets.UTF_8));
        }
    }

    static void metrics(byte[] spec, double[] out) {
        Font f = font(new String(spec, StandardCharsets.UTF_8));
        synchronized (measurePaint) {
            if (f.metrics == null) {
                measurePaint.setTypeface(f.face);
                measurePaint.setTextSize(f.size);
                Paint.FontMetrics m = measurePaint.getFontMetrics();
                Rect b = new Rect();
                measurePaint.getTextBounds("H", 0, 1, b);
                f.metrics = new double[] { -m.ascent, m.descent, m.leading, -b.top };
            }
            System.arraycopy(f.metrics, 0, out, 0, 4);
        }
    }

    // ---------------- run-time pixels (the painter's `bitmap` op) ----------------
    private static final Map<String, Bitmap> bitmaps = new HashMap<>();

    /** UIKit's pixels for bitmap `id`: premultiplied BGRA rows, kept as a premultiplied RGBA Bitmap. */
    static void bitmap(byte[] id, int w, int h, int bpr, byte[] data) {
        byte[] px = new byte[w * h * 4];
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            int s = y * bpr + x * 4, o = (y * w + x) * 4;
            px[o] = data[s + 2]; px[o + 1] = data[s + 1]; px[o + 2] = data[s]; px[o + 3] = data[s + 3];
        }
        Bitmap b = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        b.setPremultiplied(true);
        b.copyPixelsFromBuffer(java.nio.ByteBuffer.wrap(px));
        synchronized (bitmaps) { bitmaps.put(new String(id, StandardCharsets.UTF_8), b); }
    }
    static void bitmapRelease(byte[] id) { synchronized (bitmaps) { bitmaps.remove(new String(id, StandardCharsets.UTF_8)); } }
    static Bitmap bitmapFor(String id) { synchronized (bitmaps) { return bitmaps.get(id); } }

    // ---------------- the surface ----------------
    /** width, height (points), scale, scheme, safe area top, leading, bottom, trailing: waits for the view's layout. */
    static void surface(double[] out) throws InterruptedException {
        Host h = host;
        if (h == null) throw new IllegalStateException("no activity to show the app in");
        SwiftUIView v;
        synchronized (lock) {
            if (active == null) h.showSwiftUI(new SwiftUIView(context));
            long until = System.currentTimeMillis() + 10_000;
            while ((active == null || active.getWidth() == 0) && System.currentTimeMillis() < until) lock.wait(100);
            if (active == null || active.getWidth() == 0) throw new IllegalStateException("the SwiftUI view was never laid out");
            v = active;
        }
        screenOf(v, out);
        synchronized (lock) { surfaceRead = true; }
    }

    private static boolean surfaceRead;   // guarded by lock: the app has read the screen, so a resize is an event to it

    /** The view's screen as surface() answers it: width, height (points), scale, scheme, safe area top, leading, bottom, trailing. */
    private static void screenOf(SwiftUIView v, double[] out) {
        float d = v.getResources().getDisplayMetrics().density;
        out[0] = v.getWidth() / d; out[1] = v.getHeight() / d; out[2] = d;
        out[3] = v.dark() ? 1 : 0;
        WindowInsets in = v.getRootWindowInsets();
        if (in != null) {
            int top = in.getSystemWindowInsetTop(), left = in.getSystemWindowInsetLeft(), bottom = in.getSystemWindowInsetBottom(), right = in.getSystemWindowInsetRight();
            if (in.getDisplayCutout() != null) {
                top = Math.max(top, in.getDisplayCutout().getSafeInsetTop()); left = Math.max(left, in.getDisplayCutout().getSafeInsetLeft());
                bottom = Math.max(bottom, in.getDisplayCutout().getSafeInsetBottom()); right = Math.max(right, in.getDisplayCutout().getSafeInsetRight());
            }
            out[4] = top / d; out[5] = left / d; out[6] = bottom / d; out[7] = right / d;
        }
    }

    /** The screen resized while the app runs (a rotation: the activity handles orientation changes itself): event 13, the
     *  screen's size, scale and safe area (and orientation 0: UIKit takes it from the size), as the lab's hosts hand it over. */
    @Override protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        boolean read; synchronized (lock) { read = surfaceRead && active == this; }
        if (!read || oldw == 0 || w == 0 || (w == oldw && h == oldh)) return;
        double[] s = new double[8]; screenOf(this, s);
        nativeEvent(13, new double[] { s[0], s[1], s[2], s[4], s[5], s[6], s[7], 0 });
    }

    /** A HEIF (HEVC-coded) image of an asset catalog, decoded by the platform (BitmapFactory: HEIF since Android 9): width and
     *  height (big-endian ints) then straight RGBA8 rows in sRGB; null when the platform cannot decode it. */
    static byte[] decodeHeif(byte[] file) {
        BitmapFactory.Options o = new BitmapFactory.Options();
        o.inPreferredConfig = Bitmap.Config.ARGB_8888; o.inPremultiplied = false;
        o.inPreferredColorSpace = android.graphics.ColorSpace.get(android.graphics.ColorSpace.Named.SRGB);
        Bitmap b = BitmapFactory.decodeByteArray(file, 0, file.length, o);
        if (b == null) return null;
        if (b.getConfig() != Bitmap.Config.ARGB_8888) { Bitmap c = b.copy(Bitmap.Config.ARGB_8888, false); b.recycle(); if (c == null) return null; b = c; }
        java.nio.ByteBuffer buf = java.nio.ByteBuffer.allocate(8 + b.getWidth() * b.getHeight() * 4);
        buf.putInt(b.getWidth()).putInt(b.getHeight());
        b.copyPixelsToBuffer(buf);   // ARGB_8888 is laid out R, G, B, A in memory; not premultiplied, as decoded
        b.recycle();
        return buf.array();
    }

    boolean dark() { return (getResources().getConfiguration().uiMode & Configuration.UI_MODE_NIGHT_MASK) == Configuration.UI_MODE_NIGHT_YES; }

    @Override protected void onLayout(boolean changed, int l, int t, int r, int b) {
        super.onLayout(changed, l, t, r, b);
        if (r - l > 0) synchronized (lock) { active = this; lock.notifyAll(); }
    }

    // ---------------- frames ----------------
    static int present(byte[] json, double timeMs) throws Exception {
        Frame f = Frame.parse(new JSONObject(new String(json, StandardCharsets.UTF_8)));
        SwiftUIView v;
        synchronized (lock) { v = active; }
        if (v != null) { v.frame = f; v.postInvalidateOnAnimation(); }
        for (String u : f.unsupported) report(u);
        return closed ? 1 : 0;
    }

    static int openUrl(byte[] url) {
        report("open URL " + new String(url, StandardCharsets.UTF_8) + " (listed, not followed)");
        return 1;
    }

    static void report(String what) {
        synchronized (reported) { if (!reported.add(what)) return; }
        Host h = host;
        android.util.Log.i("iosswiftui", "not painted as on iOS: " + what);
        if (h != null) h.log("[swiftui] not painted as on iOS: " + what + "\n");
    }

    @Override protected void onDraw(Canvas c) {
        int bg = dark() ? Color.BLACK : Color.WHITE;
        c.drawColor(bg);
        Frame f = frame;
        if (f == null) return;
        int base = c.save();
        float d = getResources().getDisplayMetrics().density;
        c.scale(d, d);
        f.paint(c, d, getWidth(), getHeight(), bg);
        if (c.getSaveCount() != base + 1) report("unbalanced save / layer ops");
        c.restoreToCount(base);
    }

    // ---------------- text input ----------------
    // The field the guest focused (swiftui_host_text_input_focus, also UIKit's): this view becomes the platform's text
    // editor, so the keyboard (soft or hardware), IME composition and paste edit `edit`; every change goes back as the
    // guest's text input event (5: field, 0 text / 1 submit / 2 blur, selection in UTF-16 offsets, the UTF-8 bytes),
    // as the lab page's DOM input does. The app draws the field; nothing of the editor is drawn here.
    // flags (WASIHostServices.swift): 1 secure, bits 4-7 the submit label, bits 8-15 the keyboard type, bit 16 multiline.
    private int field = -1, fieldFlags;
    private final Editable edit = Editable.Factory.getInstance().newEditable("");
    private static final String[] KEYBOARD_TYPES = { "default", "asciiCapable", "numbersAndPunctuation", "URL", "numberPad", "phonePad",
        "namePhonePad", "emailAddress", "decimalPad", "twitter", "webSearch", "asciiCapableNumberPad" };   // as host-services.mjs
    private static final String[] SUBMIT_LABELS = { "done", "go", "send", "join", "route", "search", "return", "next", "continue" };

    /** From the guest's thread. */
    static void textFocus(int id, double x, double y, double w, double h, int flags, byte[] text) {
        SwiftUIView v; synchronized (lock) { v = active; }
        if (v == null) return;
        String t = new String(text, StandardCharsets.UTF_8);
        v.post(() -> v.focusField(id, flags, t));
    }
    static void textBlur(int id) {
        SwiftUIView v; synchronized (lock) { v = active; }
        if (v != null) v.post(() -> { if (v.field == id) v.endField(); });
    }
    private void focusField(int id, int flags, String text) {
        InputMethodManager imm = (InputMethodManager) getContext().getSystemService(Context.INPUT_METHOD_SERVICE);
        boolean same = field == id && fieldFlags == flags;
        field = id; fieldFlags = flags;
        if (!edit.toString().equals(text)) { edit.replace(0, edit.length(), text); Selection.setSelection(edit, edit.length()); }   // the caret at the end, as UIKit's setText:
        else if (!same) Selection.setSelection(edit, edit.length());
        if (!hasFocus()) requestFocus();
        if (!same) imm.restartInput(this);
        imm.showSoftInput(this, 0);
        report("the keyboard's height is not given to the app (its safe area stays the screen's)");
    }
    private void endField() {
        field = -1;
        InputMethodManager imm = (InputMethodManager) getContext().getSystemService(Context.INPUT_METHOD_SERVICE);
        imm.hideSoftInputFromWindow(getWindowToken(), 0);
        imm.restartInput(this);
    }
    private void sendText() {
        if (field < 0) return;
        nativeText(field, 0, Selection.getSelectionStart(edit), Selection.getSelectionEnd(edit), edit.toString().getBytes(StandardCharsets.UTF_8));
    }
    private boolean multiline() { return (fieldFlags & (1 << 16)) != 0; }
    private void submit() { if (field >= 0) nativeText(field, 1, 0, 0, new byte[0]); }

    @Override public boolean onCheckIsTextEditor() { return field >= 0; }

    @Override public InputConnection onCreateInputConnection(EditorInfo out) {
        if (field < 0) return null;
        String kb = KEYBOARD_TYPES[Math.min((fieldFlags >> 8) & 0xff, KEYBOARD_TYPES.length - 1)];
        String label = ((fieldFlags >> 4) & 0xf) < SUBMIT_LABELS.length ? SUBMIT_LABELS[(fieldFlags >> 4) & 0xf] : "return";
        int type;
        switch (kb) {
            case "numberPad": case "asciiCapableNumberPad": type = InputType.TYPE_CLASS_NUMBER; break;
            case "decimalPad": type = InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_FLAG_DECIMAL; break;
            case "phonePad": case "namePhonePad": type = InputType.TYPE_CLASS_PHONE; break;
            case "emailAddress": type = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_EMAIL_ADDRESS; break;
            case "URL": type = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI; break;
            default: type = InputType.TYPE_CLASS_TEXT;
        }
        if ((fieldFlags & 1) != 0) type = (type & InputType.TYPE_MASK_CLASS) == InputType.TYPE_CLASS_NUMBER
            ? type | InputType.TYPE_NUMBER_VARIATION_PASSWORD : InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD;
        if (multiline()) type |= InputType.TYPE_TEXT_FLAG_MULTI_LINE;
        out.inputType = type;
        int action;
        switch (label) {
            case "go": case "join": case "route": action = EditorInfo.IME_ACTION_GO; break;
            case "send": action = EditorInfo.IME_ACTION_SEND; break;
            case "search": action = EditorInfo.IME_ACTION_SEARCH; break;
            case "next": case "continue": action = EditorInfo.IME_ACTION_NEXT; break;
            case "done": action = EditorInfo.IME_ACTION_DONE; break;
            default: action = EditorInfo.IME_ACTION_DONE;   // "return": the key that ends a one-line field
        }
        out.imeOptions = action | EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_FLAG_NO_FULLSCREEN;
        out.initialSelStart = Selection.getSelectionStart(edit); out.initialSelEnd = Selection.getSelectionEnd(edit);
        return new BaseInputConnection(this, true) {
            @Override public Editable getEditable() { return edit; }
            @Override public boolean endBatchEdit() { boolean r = super.endBatchEdit(); sendText(); return r; }
            @Override public boolean commitText(CharSequence t, int pos) {
                if (!multiline() && t != null && t.toString().equals("\n")) { submit(); return true; }
                boolean r = super.commitText(t, pos); sendText(); return r;
            }
            @Override public boolean setComposingText(CharSequence t, int pos) { boolean r = super.setComposingText(t, pos); sendText(); return r; }
            @Override public boolean finishComposingText() { boolean r = super.finishComposingText(); sendText(); return r; }
            @Override public boolean deleteSurroundingText(int b, int a) { boolean r = super.deleteSurroundingText(b, a); sendText(); return r; }
            @Override public boolean setSelection(int st, int en) { boolean r = super.setSelection(st, en); sendText(); return r; }
            @Override public boolean performEditorAction(int a) { submit(); return true; }
        };
    }

    // a hardware keyboard (the emulator's) that the IME did not take: edits, Enter submits a one-line field
    @Override public boolean onKeyDown(int code, KeyEvent e) {
        if (field < 0) return super.onKeyDown(code, e);
        int s = Math.max(0, Selection.getSelectionStart(edit)), en = Math.max(0, Selection.getSelectionEnd(edit));
        int a = Math.min(s, en), b = Math.max(s, en);
        if (code == KeyEvent.KEYCODE_ENTER || code == KeyEvent.KEYCODE_NUMPAD_ENTER) {
            if (!multiline()) { submit(); return true; }
            edit.replace(a, b, "\n"); sendText(); return true;
        }
        if (code == KeyEvent.KEYCODE_DEL) { if (a != b) edit.delete(a, b); else if (a > 0) edit.delete(Character.offsetByCodePoints(edit, a, -1), a); sendText(); return true; }
        if (code == KeyEvent.KEYCODE_FORWARD_DEL) { if (a != b) edit.delete(a, b); else if (a < edit.length()) edit.delete(a, Character.offsetByCodePoints(edit, a, 1)); sendText(); return true; }
        if (code == KeyEvent.KEYCODE_DPAD_LEFT) { int p = a == b && a > 0 ? Character.offsetByCodePoints(edit, a, -1) : a; Selection.setSelection(edit, p); sendText(); return true; }
        if (code == KeyEvent.KEYCODE_DPAD_RIGHT) { int p = a == b && b < edit.length() ? Character.offsetByCodePoints(edit, b, 1) : b; Selection.setSelection(edit, p); sendText(); return true; }
        int u = e.getUnicodeChar();
        if (u > 0 && !Character.isISOControl(u)) { edit.replace(a, b, new String(Character.toChars(u))); sendText(); return true; }
        return super.onKeyDown(code, e);
    }

    // ---------------- touches ----------------
    @Override public boolean onTouchEvent(MotionEvent e) {
        float d = getResources().getDisplayMetrics().density;
        int a = e.getActionMasked();
        int phase;
        int idx;
        switch (a) {
            case MotionEvent.ACTION_DOWN: pointer = e.getPointerId(0); phase = 0; idx = 0; break;
            case MotionEvent.ACTION_MOVE: idx = e.findPointerIndex(pointer); phase = 1; break;
            case MotionEvent.ACTION_POINTER_UP: idx = e.getActionIndex(); if (e.getPointerId(idx) != pointer) return true; phase = 2; break;
            case MotionEvent.ACTION_UP: idx = e.findPointerIndex(pointer); phase = 2; break;
            case MotionEvent.ACTION_CANCEL: idx = e.findPointerIndex(pointer); phase = 3; break;
            default: return true;   // a second finger: SwiftUI's single pointer stays the first one
        }
        if (idx < 0) return true;
        nativeEvent(1, new double[] { phase, e.getX(idx) / d, e.getY(idx) / d, e.getEventTime() });
        if (phase >= 2) pointer = -1;
        return true;
    }

    // ---------------- the op stream ----------------
    static final int SAVE = 0, RESTORE = 1, CLIP = 2, LAYER = 3, MASK = 4, END = 5, FILL = 6, STROKE = 7, TEXT = 8, BITMAP = 9, IMAGE = 10, SYMBOL = 11, GLASS = 12, END_GLASS = 13;

    // CGBlendMode raw value -> BlendMode (null: none). As canvas-painter.mjs's BLEND.
    static final BlendMode[] BLEND = {
        BlendMode.SRC_OVER, BlendMode.MULTIPLY, BlendMode.SCREEN, BlendMode.OVERLAY, BlendMode.DARKEN, BlendMode.LIGHTEN,
        BlendMode.COLOR_DODGE, BlendMode.COLOR_BURN, BlendMode.SOFT_LIGHT, BlendMode.HARD_LIGHT, BlendMode.DIFFERENCE,
        BlendMode.EXCLUSION, BlendMode.HUE, BlendMode.SATURATION, BlendMode.COLOR, BlendMode.LUMINOSITY, BlendMode.CLEAR,
        BlendMode.SRC, BlendMode.SRC_IN, BlendMode.SRC_OUT, BlendMode.SRC_ATOP, BlendMode.DST_OVER, BlendMode.DST_IN,
        BlendMode.DST_OUT, BlendMode.DST_ATOP, BlendMode.XOR, null, BlendMode.PLUS,
    };

    static final class Op {
        int kind;
        Path path;
        Paint paint;      // a leaf's paint, a layer's or mask's composite paint (null: a plain save)
        Matrix transform;
        String text; float x, y;
        String id; RectF dst;   // BITMAP, IMAGE
        Img img;          // IMAGE
        int argb;         // SYMBOL: its color
        int restores = 1; // END: 2 when the layer had a mask
        boolean inverse;  // LAYER: its mask's alpha removes (maskInverse)
        float[] shadow;   // LAYER: r g b a, sigma, dx, dy
        int end = -1;     // GLASS: the index of its END_GLASS
        boolean clear, dark; Integer tint;   // GLASS: its variant, scheme and tint
    }

    /** An asset image's drawing, as the lab's image-painter.mjs: nine-part slicing (caps keep their size, edges and center
     *  stretch or tile), a template as an alpha mask filled with its color (source-in), the command's opacity. */
    static final class Img {
        String name; double pointW, pointH; double[] insets; String mode; Integer tint;

        // planImage: {sx, sy, sw, sh, dx, dy, dw, dh, tileX, tileY, unitW, unitH} in bitmap pixels and points
        List<double[]> plan(RectF d, int bw, int bh) {
            List<double[]> ops = new ArrayList<>();
            double x = d.left, y = d.top, w = d.width(), h = d.height(), rx = bw / pointW, ry = bh / pointH;
            if (insets == null && mode == null) { ops.add(new double[] { 0, 0, bw, bh, x, y, w, h, 0, 0, 0, 0 }); return ops; }
            double top = insets == null ? 0 : insets[0], lead = insets == null ? 0 : insets[1], bot = insets == null ? 0 : insets[2], trail = insets == null ? 0 : insets[3];
            boolean tile = "tile".equals(mode);
            double fitW = Math.min(1, w / Math.max(lead + trail, 1e-9)), fitH = Math.min(1, h / Math.max(top + bot, 1e-9));
            double dl = lead * fitW, dr = trail * fitW, dt = top * fitH, db = bot * fitH;
            double[][] cols = { { 0, lead, 0, dl, 0 }, { lead, pointW - trail, dl, w - dr, 1 }, { pointW - trail, pointW, w - dr, w, 0 } };
            double[][] rows = { { 0, top, 0, dt, 0 }, { top, pointH - bot, dt, h - db, 1 }, { pointH - bot, pointH, h - db, h, 0 } };
            for (double[] r : rows) for (double[] col : cols) {
                if (col[1] - col[0] <= 0 || r[1] - r[0] <= 0 || col[3] - col[2] <= 0 || r[3] - r[2] <= 0) continue;
                ops.add(new double[] { col[0] * rx, r[0] * ry, (col[1] - col[0]) * rx, (r[1] - r[0]) * ry, x + col[2], y + r[2], col[3] - col[2], r[3] - r[2],
                    tile && col[4] == 1 ? 1 : 0, tile && r[4] == 1 ? 1 : 0, col[1] - col[0], r[1] - r[0] });
            }
            return ops;
        }

        private static void draw(Canvas c, Bitmap b, List<double[]> ops, Paint p) {
            for (double[] o : ops) {
                Rect src = new Rect((int) Math.round(o[0]), (int) Math.round(o[1]), (int) Math.round(o[0] + o[2]), (int) Math.round(o[1] + o[3]));
                if (o[8] == 0 && o[9] == 0) { c.drawBitmap(b, src, new RectF((float) o[4], (float) o[5], (float) (o[4] + o[6]), (float) (o[5] + o[7])), p); continue; }
                // a tiled part: whole units of the source part from its top-left, cut at the part's edge
                double uw = o[8] != 0 ? o[10] : o[6], uh = o[9] != 0 ? o[11] : o[7];
                int n = c.save();
                c.clipRect((float) o[4], (float) o[5], (float) (o[4] + o[6]), (float) (o[5] + o[7]));
                for (double ty = o[5]; ty < o[5] + o[7] - 1e-6; ty += uh)
                    for (double tx = o[4]; tx < o[4] + o[6] - 1e-6; tx += uw)
                        c.drawBitmap(b, src, new RectF((float) tx, (float) ty, (float) (tx + uw), (float) (ty + uh)), p);
                c.restoreToCount(n);
            }
        }

        void paint(Canvas c, Bitmap b, RectF d, Paint p) {
            List<double[]> ops = plan(d, b.getWidth(), b.getHeight());
            if (tint == null) { draw(c, b, ops, p); return; }
            Paint layer = new Paint(); layer.setAlpha(p.getAlpha());
            int n = c.saveLayer(d, layer);
            Paint px = new Paint(); px.setFilterBitmap(p.isFilterBitmap());
            draw(c, b, ops, px);
            Paint fill = new Paint(); fill.setColor(tint); fill.setBlendMode(BlendMode.SRC_IN);
            c.drawRect(d, fill);
            c.restoreToCount(n);
        }
    }

    static final class Frame {
        final List<Op> ops = new ArrayList<>();
        final Set<String> unsupported = new LinkedHashSet<>();
        boolean hasGlass;

        /** An open layer: a shadowed one is recorded in `node` and composited over its blurred shadow at its END. */
        private static final class Rec { Op layer; RenderNode node; Canvas parent; int count; }

        /** Paints the frame on `c` (scaled to points by `d`, the view `vw` x `vh` pixels, over `background`). A layer with a
         *  shadow is recorded in a RenderNode and drawn twice at its end: tinted with the shadow's color, blurred (its radius
         *  is the Gaussian's sigma in points, as the lab's canvas painter takes it) and offset, then as it is: the canvas
         *  shadow of the lab's painter. Liquid Glass (a `glass` ... `endGlass` bracket) is drawn from what is painted before
         *  it (GlassPainter.java) in place of the measured result between the brackets. Both need a hardware canvas (API
         *  31's RenderEffect); otherwise they are reported and the shadow left out, the glass drawn as its measured result. */
        void paint(Canvas root, float d, int vw, int vh, int background) {
            boolean hw = root.isHardwareAccelerated() && android.os.Build.VERSION.SDK_INT >= 31;
            if (hasGlass && !hw) report(GlassPainter.NO_BACKDROP);
            paintRange(root, d, vw, vh, background, ops.size(), hw, hw && hasGlass ? new HashMap<>() : null);
        }

        /** Paints ops [0, end) and closes what is still open there (a backdrop is the frame painted up to a glass). */
        private void paintRange(Canvas root, float d, int vw, int vh, int background, int end, boolean hw, Map<Integer, RenderNode> backdrops) {
            Canvas c = root;
            int base = root.getSaveCount();
            ArrayDeque<Rec> layers = new ArrayDeque<>();
            for (int i = 0; i < end; i++) {
                Op o = ops.get(i);
                switch (o.kind) {
                    case SAVE: c.save(); break;
                    case RESTORE: c.restore(); break;
                    case CLIP: c.clipPath(o.path); break;
                    case LAYER: {
                        Rec r = new Rec(); r.layer = o; r.parent = c;
                        if (o.shadow != null && hw) {
                            r.node = new RenderNode("layer");
                            r.node.setPosition(0, 0, vw, vh);
                            c = r.node.beginRecording(vw, vh);
                            r.count = c.save();
                            c.scale(d, d);
                        } else {
                            if (o.shadow != null) report("layer shadow (needs a hardware canvas on Android 12 or later)");
                            r.count = c.getSaveCount();
                            if (o.paint == null) c.save(); else c.saveLayer(null, o.paint);
                        }
                        layers.push(r);
                        break;
                    }
                    case MASK: c.saveLayer(null, o.paint); break;
                    case END: { Rec r = layers.poll(); if (r != null) c = close(c, r, d, vw, vh); break; }
                    case GLASS: {
                        if (backdrops == null || o.end < 0) break;   // no backdrop: the measured result between the brackets
                        RenderNode b = backdrops.get(i);
                        if (b == null) {
                            b = new RenderNode("backdrop");
                            b.setPosition(0, 0, vw, vh);
                            Canvas bc = b.beginRecording(vw, vh);
                            bc.drawColor(background);
                            bc.scale(d, d);
                            paintRange(bc, d, vw, vh, background, i, hw, backdrops);
                            b.endRecording();
                            backdrops.put(i, b);
                        }
                        GlassPainter.paint(c, o, b, d, vw, vh);
                        i = Math.min(o.end, end - 1);   // the measured result is not drawn
                        break;
                    }
                    case END_GLASS: break;
                    default: {
                        int n = 0;
                        if (o.transform != null) { n = c.save(); c.concat(o.transform); }
                        if (o.kind == TEXT) c.drawText(o.text, o.x, o.y, o.paint);
                        else if (o.kind == SYMBOL) SfSymbols.paint(c, o.id, o.dst, o.argb, o.paint);
                        else if (o.kind == IMAGE) {
                            Bitmap b = bitmapFor(o.id);
                            if (b == null) report("image \"" + o.img.name + "\" (bitmap not decoded)");
                            else o.img.paint(c, b, o.dst, o.paint);
                        }
                        else if (o.kind == BITMAP) {
                            Bitmap b = bitmapFor(o.id);
                            if (b == null) report("bitmap " + o.id + " (pixels not supplied)");
                            else c.drawBitmap(b, null, o.dst, o.paint);
                        }
                        else c.drawPath(o.path, o.paint);
                        if (o.transform != null) c.restoreToCount(n);
                    }
                }
            }
            if (end < ops.size()) {   // a backdrop: close the layers open at the glass
                while (!layers.isEmpty()) c = close(c, layers.poll(), d, vw, vh);
                root.restoreToCount(base);
            }
        }

        /** Ends layer `r` on `c`; returns the canvas drawing continues on. */
        private static Canvas close(Canvas c, Rec r, float d, int vw, int vh) {
            c.restoreToCount(r.count);
            if (r.node == null) return c;
            r.node.endRecording();
            c = r.parent;
            float[] sh = r.layer.shadow;   // r g b a (0..1), sigma, dx, dy (points)
            RenderNode shadow = new RenderNode("shadow");
            shadow.setPosition(0, 0, vw, vh);
            Canvas sc = shadow.beginRecording(vw, vh);
            sc.drawRenderNode(r.node);
            shadow.endRecording();
            int col = Color.argb(Math.round(sh[3] * 255), Math.round(sh[0] * 255), Math.round(sh[1] * 255), Math.round(sh[2] * 255));
            android.graphics.RenderEffect fx = android.graphics.RenderEffect.createColorFilterEffect(
                new android.graphics.PorterDuffColorFilter(col, android.graphics.PorterDuff.Mode.SRC_IN));
            float sigma = sh[4] * d;
            if (sigma > 0.5f) {   // Skia's radius -> sigma is 0.57735 r + 0.5
                float rad = (sigma - 0.5f) / 0.57735f;
                fx = android.graphics.RenderEffect.createBlurEffect(rad, rad, fx, Shader.TileMode.DECAL);
            }
            fx = android.graphics.RenderEffect.createOffsetEffect(sh[5] * d, sh[6] * d, fx);
            shadow.setRenderEffect(fx);
            int n = c.save();
            c.scale(1 / d, 1 / d);
            if (r.layer.paint != null) c.saveLayer(null, r.layer.paint);
            c.drawRenderNode(shadow);
            c.drawRenderNode(r.node);
            c.restoreToCount(n);
            return c;
        }

        static Frame parse(JSONObject j) throws Exception {
            Frame f = new Frame();
            JSONArray un = j.optJSONArray("unsupported");
            if (un != null) for (int i = 0; i < un.length(); i++) f.unsupported.add(String.valueOf(un.get(i)));
            JSONArray cmds = j.getJSONArray("commands");
            // a layer with no alpha, blend, filter, shadow or mask, and no blended leaf inside, is a plain save
            int n = cmds.length();
            boolean[] trivial = new boolean[n];
            ArrayDeque<int[]> st = new ArrayDeque<>();   // {index, plain, blendInside}
            for (int i = 0; i < n; i++) {
                JSONObject c = cmds.getJSONObject(i);
                String k = c.getString("kind");
                if (k.equals("layer")) {
                    boolean plain = c.optDouble("alpha", 1) == 1 && c.optInt("blend", 0) == 0 && !c.has("filters") && !c.has("shadow") && !c.has("mask");
                    st.push(new int[] { i, plain ? 1 : 0, 0 });
                } else if (k.equals("mask")) {
                    if (!st.isEmpty()) st.peek()[1] = 0;
                } else if (k.equals("endLayer")) {
                    int[] t = st.pop();
                    trivial[t[0]] = t[1] == 1 && t[2] == 0;
                    if (t[2] == 1 && !st.isEmpty()) st.peek()[2] = 1;
                } else if (c.optInt("blend", 0) != 0 && !st.isEmpty()) st.peek()[2] = 1;
            }
            ArrayDeque<Op> layers = new ArrayDeque<>();
            ArrayDeque<Integer> glass = new ArrayDeque<>();
            for (int i = 0; i < n; i++) {
                JSONObject c = cmds.getJSONObject(i);
                String k = c.getString("kind");
                Op o = new Op();
                switch (k) {
                    case "save": o.kind = SAVE; break;
                    case "restore": o.kind = RESTORE; break;
                    case "clip": o.kind = CLIP; o.path = trace(c.getJSONArray("d")); evenOdd(o.path, c); break;
                    case "layer": {
                        o.kind = LAYER;
                        if (!trivial[i]) o.paint = layerPaint(c, f.unsupported);
                        o.inverse = c.optBoolean("maskInverse", false);
                        JSONObject sh = c.optJSONObject("shadow");
                        if (sh != null) {
                            JSONArray sc = sh.getJSONArray("rgba");
                            o.shadow = new float[] { (float) sc.getDouble(0), (float) sc.getDouble(1), (float) sc.getDouble(2), (float) sc.getDouble(3),
                                (float) sh.optDouble("r", 0), (float) sh.optDouble("dx", 0), (float) sh.optDouble("dy", 0) };
                        }
                        layers.push(o);
                        break;
                    }
                    case "mask": {
                        o.kind = MASK;
                        Op layer = layers.peek();
                        if (layer == null) { f.unsupported.add("mask outside a layer"); continue; }
                        layer.restores = 2;
                        o.paint = new Paint();
                        o.paint.setBlendMode(layer.inverse ? BlendMode.DST_OUT : BlendMode.DST_IN);
                        break;
                    }
                    case "endLayer": {
                        o.kind = END;
                        Op layer = layers.poll();
                        if (layer == null) { f.unsupported.add("unbalanced layer ops"); continue; }
                        o.restores = layer.restores;
                        break;
                    }
                    case "glass": {   // GlassBackdropMarker.swift: the glass's shape (points, placed by transform)
                        o.kind = GLASS;
                        o.path = trace(c.getJSONArray("d"));
                        JSONArray tr = c.optJSONArray("transform");
                        if (tr != null) {
                            o.transform = new Matrix();
                            o.transform.setValues(new float[] { (float) tr.getDouble(0), (float) tr.getDouble(2), (float) tr.getDouble(4),
                                (float) tr.getDouble(1), (float) tr.getDouble(3), (float) tr.getDouble(5), 0, 0, 1 });
                        }
                        o.clear = "clear".equals(c.optString("variant"));
                        o.dark = c.optBoolean("dark", false);
                        JSONArray t = c.optJSONArray("tint");
                        if (t != null) o.tint = color(t);
                        glass.push(f.ops.size());
                        f.hasGlass = true;
                        break;
                    }
                    case "endGlass": {
                        o.kind = END_GLASS;
                        Integer g = glass.poll();
                        if (g == null) { f.unsupported.add("unbalanced glass ops"); continue; }
                        f.ops.get(g).end = f.ops.size();
                        break;
                    }
                    default:
                        if (!leaf(c, k, o, f.unsupported)) continue;
                }
                f.ops.add(o);
            }
            // the lab's report of its measured stand-in: this painter draws the glass from its backdrop instead
            if (f.hasGlass && android.os.Build.VERSION.SDK_INT >= 31) f.unsupported.removeIf(u -> u.startsWith("Liquid Glass (drawn as"));
            return f;
        }

        private static Paint layerPaint(JSONObject c, Set<String> un) throws Exception {
            Paint p = new Paint();
            p.setAlpha((int) Math.round(Math.max(0, Math.min(1, c.optDouble("alpha", 1))) * 255));
            p.setBlendMode(blend(c.optInt("blend", 0), un));
            JSONArray fs = c.optJSONArray("filters");
            if (fs != null) {
                ColorMatrix cm = null;
                for (int i = 0; i < fs.length(); i++) {
                    JSONObject fl = fs.getJSONObject(i);
                    String t = fl.optString("f");
                    if (t.equals("matrix")) {
                        JSONArray m = fl.getJSONArray("m");
                        float[] v = new float[20];
                        for (int k = 0; k < 20; k++) v[k] = (float) m.getDouble(k) * (k % 5 == 4 ? 255 : 1);
                        ColorMatrix fm = new ColorMatrix(v);
                        if (cm == null) cm = fm; else cm.postConcat(fm);
                    } else un.add(t.equals("blur") ? "blur filter" : "layer filter " + t);
                }
                if (cm != null) p.setColorFilter(new ColorMatrixColorFilter(cm));
            }
            return p;
        }

        private static BlendMode blend(int raw, Set<String> un) {
            if (raw == 0) return BlendMode.SRC_OVER;
            BlendMode b = raw < BLEND.length ? BLEND[raw] : null;
            if (b == null) { un.add("blend mode " + raw); return BlendMode.SRC_OVER; }
            return b;
        }

        private static boolean leaf(JSONObject c, String k, Op o, Set<String> un) throws Exception {
            Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
            int blendRaw = c.optInt("blend", 0);
            if (blendRaw != 0) {
                p.setBlendMode(blend(blendRaw, un));
                if (blendRaw == 16 || blendRaw == 17 || blendRaw == 18 || blendRaw == 19 || blendRaw == 22 || blendRaw == 24)
                    un.add("blend mode " + blendRaw + " (CoreGraphics bounds it to the shape)");
            }
            if (c.optBoolean("aa", true) == false) un.add("aliased fill drawn anti-aliased");
            JSONArray tr = c.optJSONArray("transform");
            if (tr != null) {
                o.transform = new Matrix();
                o.transform.setValues(new float[] { (float) tr.getDouble(0), (float) tr.getDouble(2), (float) tr.getDouble(4),
                        (float) tr.getDouble(1), (float) tr.getDouble(3), (float) tr.getDouble(5), 0, 0, 1 });
            }
            o.paint = p;
            switch (k) {
                case "text": {
                    o.kind = TEXT;
                    Font f = font(c.getString("font"));
                    p.setTypeface(f.face);
                    p.setTextSize(f.size);
                    double ls = c.optDouble("letterSpacing", 0);
                    if (ls != 0 && f.size > 0) p.setLetterSpacing((float) (ls / f.size));
                    p.setColor(color(c.getJSONArray("rgba")));
                    o.text = c.getString("text");
                    o.x = (float) c.getDouble("x");
                    o.y = (float) c.getDouble("y");   // the baseline (canvas textBaseline 'alphabetic')
                    return true;
                }
                case "stroke": {
                    o.kind = STROKE;
                    o.path = trace(c.getJSONArray("d"));
                    if (!style(c, p, un)) return false;
                    JSONObject s = c.getJSONObject("stroke");
                    p.setStyle(Paint.Style.STROKE);
                    p.setStrokeWidth((float) s.optDouble("w", 1));
                    p.setStrokeCap(new Paint.Cap[] { Paint.Cap.BUTT, Paint.Cap.ROUND, Paint.Cap.SQUARE }[clampIdx(s.optInt("cap", 0), 3)]);
                    p.setStrokeJoin(new Paint.Join[] { Paint.Join.MITER, Paint.Join.ROUND, Paint.Join.BEVEL }[clampIdx(s.optInt("join", 0), 3)]);
                    p.setStrokeMiter((float) s.optDouble("miter", 10));
                    JSONArray dash = s.optJSONArray("dash");
                    if (dash != null && dash.length() > 0) {
                        int dn = dash.length();
                        float[] iv = new float[dn % 2 == 0 ? dn : dn * 2];   // an odd pattern repeats, as CG and the canvas do
                        for (int i = 0; i < iv.length; i++) iv[i] = (float) dash.getDouble(i % dn);
                        p.setPathEffect(new DashPathEffect(iv, (float) s.optDouble("phase", 0)));
                    }
                    return true;
                }
                case "rect": case "ellipse": case "roundedRect": case "path": {
                    o.kind = FILL;
                    if (c.has("d")) o.path = trace(c.getJSONArray("d"));
                    else {
                        o.path = new Path();
                        float x = (float) c.getDouble("x"), y = (float) c.getDouble("y"), w = (float) c.getDouble("w"), h = (float) c.getDouble("h");
                        if (k.equals("rect")) o.path.addRect(x, y, x + w, y + h, Path.Direction.CW);
                        else if (k.equals("ellipse")) o.path.addOval(x, y, x + w, y + h, Path.Direction.CW);
                        else if (k.equals("roundedRect")) {
                            float r = (float) Math.min(Math.min(c.optDouble("rx", 0), c.optDouble("ry", 0)), Math.min(w / 2, h / 2));
                            o.path.addRoundRect(x, y, x + w, y + h, r, r, Path.Direction.CW);
                        } else { un.add("path without data"); return false; }
                    }
                    evenOdd(o.path, c);
                    return style(c, p, un);
                }
                case "image": {   // an asset catalog image: its pixels came as bitmap "car:<group id>" (swiftui_host.c)
                    o.kind = IMAGE;
                    o.id = "car:" + c.getInt("id");
                    float x = (float) c.getDouble("x"), y = (float) c.getDouble("y");
                    o.dst = new RectF(x, y, x + (float) c.getDouble("w"), y + (float) c.getDouble("h"));
                    Img im = o.img = new Img();
                    im.name = c.optString("name", "");
                    JSONArray ps = c.getJSONArray("pixelSize");
                    double is = c.optDouble("imageScale", 1);
                    im.pointW = ps.getDouble(0) / is; im.pointH = ps.getDouble(1) / is;
                    JSONArray ins = c.optJSONArray("insets");
                    if (ins != null) { im.insets = new double[4]; for (int i = 0; i < 4; i++) im.insets[i] = ins.getDouble(i); }
                    im.mode = c.isNull("mode") ? null : c.optString("mode", null);
                    if (c.optBoolean("template", false)) im.tint = color(c.getJSONArray("rgba"));
                    String q = c.optString("smooth", "low");
                    p.setFilterBitmap(!q.equals("none"));
                    double op = c.optDouble("opacity", 1);
                    if (op < 1) p.setAlpha((int) Math.round(Math.max(0, op) * 255));
                    return true;
                }
                case "symbolPlaceholder": {   // an SF Symbol: a free stand-in of the same meaning (SfSymbols.java)
                    o.kind = SYMBOL;
                    o.id = c.getString("name");
                    float x = (float) c.getDouble("x"), y = (float) c.getDouble("y");
                    o.dst = new RectF(x, y, x + (float) c.getDouble("w"), y + (float) c.getDouble("h"));
                    o.argb = color(c.getJSONArray("rgba"));
                    double op = c.optDouble("opacity", 1);
                    if (op < 1) p.setAlpha((int) Math.round(Math.max(0, op) * 255));
                    if (context != null) SfSymbols.load(context);
                    return true;
                }
                case "bitmap": {
                    o.kind = BITMAP;
                    o.id = c.getString("id");
                    float x = (float) c.getDouble("x"), y = (float) c.getDouble("y");
                    o.dst = new RectF(x, y, x + (float) c.getDouble("w"), y + (float) c.getDouble("h"));
                    String q = c.optString("quality", "low");
                    p.setFilterBitmap(!q.equals("none"));
                    double op = c.optDouble("opacity", 1);
                    if (op < 1) p.setAlpha((int) Math.round(Math.max(0, op) * 255));
                    return true;
                }
                default: un.add("op " + k); return false;
            }
        }

        private static int clampIdx(int i, int n) { return i < 0 || i >= n ? 0 : i; }

        private static void evenOdd(Path p, JSONObject c) { if ("evenodd".equals(c.optString("rule"))) p.setFillType(Path.FillType.EVEN_ODD); }

        /** The fill / stroke paint: a color or a gradient. false: not paintable here (named in un). */
        private static boolean style(JSONObject c, Paint p, Set<String> un) throws Exception {
            JSONObject g = c.optJSONObject("paint");
            if (g == null) { p.setColor(color(c.getJSONArray("rgba"))); return true; }
            String t = g.getString("t");
            JSONArray stops = g.getJSONArray("stops");
            JSONArray ext = g.optJSONArray("extend");
            if (ext != null && !(ext.optBoolean(0, true) && ext.optBoolean(1, true))) un.add("gradient not extended past its ends (drawn extended)");
            Shader s;
            switch (t) {
                case "linear": {
                    Stops st = stops(stops, 0, 1);
                    JSONArray p0 = g.getJSONArray("p0"), p1 = g.getJSONArray("p1");
                    s = new LinearGradient((float) p0.getDouble(0), (float) p0.getDouble(1), (float) p1.getDouble(0), (float) p1.getDouble(1), st.colors, st.pos, Shader.TileMode.CLAMP);
                    break;
                }
                case "radial": case "elliptical": {
                    double r0 = g.getDouble("r0"), r1 = g.getDouble("r1");
                    JSONArray cc = g.getJSONArray("c");
                    if (r1 <= 0) { un.add("radial gradient of radius 0"); return false; }
                    Stops st = stops(stops, r0 / r1, 1 - r0 / r1);   // the inner circle as stop offsets of one circle
                    if (t.equals("radial")) s = new RadialGradient((float) cc.getDouble(0), (float) cc.getDouble(1), (float) r1, st.colors, st.pos, Shader.TileMode.CLAMP);
                    else {
                        s = new RadialGradient(0, 0, (float) r1, st.colors, st.pos, Shader.TileMode.CLAMP);
                        Matrix m = new Matrix();
                        m.setScale((float) g.getDouble("w"), (float) g.getDouble("h"));
                        m.postTranslate((float) cc.getDouble(0), (float) cc.getDouble(1));
                        s.setLocalMatrix(m);
                    }
                    break;
                }
                case "radial2": {
                    JSONArray c0 = g.getJSONArray("c0"), c1 = g.getJSONArray("c1");
                    double r0 = g.getDouble("r0"), r1 = g.getDouble("r1");
                    if (c0.getDouble(0) != c1.getDouble(0) || c0.getDouble(1) != c1.getDouble(1) || r1 <= 0) { un.add("two-circle gradient"); return false; }
                    Stops st = stops(stops, r0 / r1, 1 - r0 / r1);
                    s = new RadialGradient((float) c0.getDouble(0), (float) c0.getDouble(1), (float) r1, st.colors, st.pos, Shader.TileMode.CLAMP);
                    break;
                }
                case "conic": {
                    JSONArray cc = g.getJSONArray("c");
                    Stops st = stops(stops, 0, 1);
                    float cx = (float) cc.getDouble(0), cy = (float) cc.getDouble(1);
                    s = new SweepGradient(cx, cy, st.colors, st.pos);
                    Matrix m = new Matrix();
                    m.setRotate((float) Math.toDegrees(g.getDouble("angle")), cx, cy);
                    s.setLocalMatrix(m);
                    break;
                }
                default: un.add("paint " + t); return false;
            }
            p.setShader(s);
            return true;
        }

        static final class Stops { int[] colors; float[] pos; }
        /** stops [[loc, r, g, b, a], ...] sorted, each location mapped to off + loc * span */
        private static Stops stops(JSONArray a, double off, double span) throws Exception {
            int n = a.length();
            double[][] s = new double[n][];
            for (int i = 0; i < n; i++) {
                JSONArray e = a.getJSONArray(i);
                s[i] = new double[] { Math.max(0, Math.min(1, e.getDouble(0))), e.getDouble(1), e.getDouble(2), e.getDouble(3), e.getDouble(4) };
            }
            Arrays.sort(s, (x, y) -> Double.compare(x[0], y[0]));
            int m = Math.max(2, n);
            Stops r = new Stops();
            r.colors = new int[m]; r.pos = new float[m];
            for (int i = 0; i < m; i++) {
                double[] e = n == 0 ? new double[] { i, 0, 0, 0, 0 } : s[Math.min(i, n - 1)];
                r.colors[i] = argb(e[1], e[2], e[3], e[4]);
                r.pos[i] = (float) (off + (n == 1 ? i : e[0]) * span);
            }
            return r;
        }

        private static Path trace(JSONArray d) throws Exception {
            Path p = new Path();
            for (int i = 0; i < d.length(); ) {
                int op = d.getInt(i);
                switch (op) {
                    case 0: p.moveTo(f(d, i + 1), f(d, i + 2)); i += 3; break;
                    case 1: p.lineTo(f(d, i + 1), f(d, i + 2)); i += 3; break;
                    case 2: p.quadTo(f(d, i + 1), f(d, i + 2), f(d, i + 3), f(d, i + 4)); i += 5; break;
                    case 3: p.cubicTo(f(d, i + 1), f(d, i + 2), f(d, i + 3), f(d, i + 4), f(d, i + 5), f(d, i + 6)); i += 7; break;
                    case 4: p.close(); i += 1; break;
                    default: throw new IllegalArgumentException("bad path op " + op + " at " + i);
                }
            }
            return p;
        }
        private static float f(JSONArray a, int i) throws Exception { return (float) a.getDouble(i); }

        static int color(JSONArray c) throws Exception { return argb(c.getDouble(0), c.getDouble(1), c.getDouble(2), c.getDouble(3)); }
        static int argb(double r, double g, double b, double a) { return Color.argb(c8(a), c8(r), c8(g), c8(b)); }
        static int c8(double v) { return (int) Math.round(Math.max(0, Math.min(1, v)) * 255); }
    }
}
