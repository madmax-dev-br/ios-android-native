package lab.iosnative;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * The painter's SF Symbol stand-ins: SF Symbols are Apple's glyphs and are never shipped, so a `symbolPlaceholder` op
 * (an SF Symbol name in a rectangle, in a color) is drawn with a free icon of the same meaning: Phosphor Icons (MIT,
 * tools/fetch-phosphor.sh), chosen by the SF name -> Phosphor name table tools/sf-to-phosphor.json (packed into the
 * APK's assets as sf-phosphor.json by tools/phosphor-pack.mjs). ".fill" picks Phosphor's fill weight. A name the table
 * lacks is resolved with the grammar of the ios-browser-lab's sf-symbols.mjs: locale and .rtl suffixes, .fill,
 * .badge.*, enclosures (.circle, .square, ...: the Phosphor -circle / -square icon when there is one), .slash, noise
 * qualifiers, the longest known prefix, then any known token; the last resort is a square, reported by name.
 */
final class SfSymbols {
    private static Map<String, String> map;
    private static final Map<String, String[][]> icons = new HashMap<>();   // phosphor name -> {regular d[], fill d[]}
    private static final Map<String, List<Path>> parsed = new HashMap<>();
    private static final Map<String, Resolved> resolved = new HashMap<>();

    static final class Resolved { String icon; boolean fill; boolean flipX; boolean fallback; }

    private static final Set<String> LOCALE = new HashSet<>(Arrays.asList("ar", "he", "hi", "ja", "ko", "zh", "th", "el",
        "cyrillic", "latin", "traditional", "simplified", "westernarabic", "indic"));
    private static final Set<String> NOISE = new HashSet<>(Arrays.asList("crop", "compact", "alt", "variant", "portrait",
        "landscape", "dashed", "dotted", "inset", "filled", "lefthalf", "righthalf", "tophalf", "bottomhalf", "leadinghalf",
        "trailinghalf", "inverse", "horizontal", "vertical", "closed", "open", "angled", "trianglehead", "small", "large", "medium"));
    private static final Set<String> ENCLOSURES = new HashSet<>(Arrays.asList("circle", "square", "rectangle", "app", "diamond",
        "triangle", "octagon", "hexagon", "shield", "bubble", "viewfinder"));

    static synchronized void load(Context ctx) {
        if (map != null) return;
        map = new HashMap<>();
        try (InputStream in = ctx.getAssets().open("sf-phosphor.json")) {
            JSONObject j = new JSONObject(new String(MainActivity.readAll(in), StandardCharsets.UTF_8));
            JSONObject m = j.getJSONObject("map");
            for (Iterator<String> it = m.keys(); it.hasNext(); ) { String k = it.next(); map.put(k, m.getString(k)); }
            JSONObject ic = j.getJSONObject("icons");
            for (Iterator<String> it = ic.keys(); it.hasNext(); ) {
                String k = it.next(); JSONObject o = ic.getJSONObject(k);
                icons.put(k, new String[][] { strings(o.getJSONArray("r")), strings(o.getJSONArray("f")) });
            }
        } catch (Exception e) {
            SwiftUIView.report("SF Symbol stand-ins not loaded (" + e + "): symbols are not drawn");
        }
    }

    private static String[] strings(JSONArray a) throws Exception {
        String[] s = new String[a.length()];
        for (int i = 0; i < s.length; i++) s[i] = a.getString(i);
        return s;
    }

    // ---------------- the name ----------------
    private static String known(String sfKey) { String p = map.get(sfKey); return p != null && icons.containsKey(p) ? p : null; }

    static synchronized Resolved resolve(String raw) {
        Resolved c = resolved.get(raw);
        if (c != null) return c;
        Resolved r = new Resolved();
        String name = raw == null ? "" : raw.trim();
        String hit = known(name);
        if (hit != null) { r.icon = hit; r.fill = name.endsWith(".fill"); resolved.put(raw, r); return r; }
        List<String> parts = new ArrayList<>(Arrays.asList(name.split("\\.")));
        while (parts.size() > 1) {   // locale / direction suffixes
            String last = parts.get(parts.size() - 1);
            if (last.equals("rtl")) { r.flipX = true; parts.remove(parts.size() - 1); continue; }
            if (LOCALE.contains(last)) { parts.remove(parts.size() - 1); continue; }
            break;
        }
        if (stripFill(parts)) r.fill = true;
        if ((hit = known(String.join(".", parts))) != null) { r.icon = hit; resolved.put(raw, r); return r; }
        int b = parts.lastIndexOf("badge");   // a corner badge: the base icon alone
        if (b > 0) { parts = new ArrayList<>(parts.subList(0, b)); if (stripFill(parts)) r.fill = true; }
        String enclosure = null;
        if (parts.size() > 1 && ENCLOSURES.contains(parts.get(parts.size() - 1)) && known(String.join(".", parts)) == null) {
            enclosure = parts.remove(parts.size() - 1);
            if (stripFill(parts)) r.fill = true;
        }
        boolean slash = false;
        int s = parts.lastIndexOf("slash");
        if (s > 0) { slash = true; parts.remove(s); if (stripFill(parts)) r.fill = true; }
        String base = known(String.join(".", parts));
        if (base == null && parts.size() > 1) {   // noise qualifiers
            List<String> clean = new ArrayList<>();
            for (String t : parts) if (!NOISE.contains(t)) clean.add(t);
            if (!clean.isEmpty()) base = known(String.join(".", clean));
        }
        for (int n = parts.size() - 1; base == null && n >= 1; n--) base = known(String.join(".", parts.subList(0, n)));   // longest prefix
        for (int i = 0; base == null && i < parts.size(); i++) base = known(parts.get(i));   // any known token
        if (base == null) { r.icon = "square"; r.fallback = true; resolved.put(raw, r); return r; }
        if (slash && icons.containsKey(base + "-slash")) base = base + "-slash";
        else if (enclosure != null && icons.containsKey(base + "-" + enclosure)) base = base + "-" + enclosure;
        r.icon = base;
        resolved.put(raw, r);
        return r;
    }

    private static boolean stripFill(List<String> parts) {
        if (parts.size() > 1 && parts.get(parts.size() - 1).equals("fill")) { parts.remove(parts.size() - 1); return true; }
        return false;
    }

    // ---------------- drawing ----------------
    /** Draws `name` into `dst` (points) in `color` (ARGB): the glyph's 16..240 box of Phosphor's 256 grid fitted and centered,
     *  as the lab fits its 1.5..22.5 box of 24. */
    static void paint(Canvas c, String name, RectF dst, int color, Paint base) {
        if (map == null || icons.isEmpty()) return;
        Resolved r = resolve(name);
        if (r.fallback) SwiftUIView.report("SF Symbol \"" + name + "\": no free stand-in, drawn as a square");
        List<Path> ps = paths(r.icon, r.fill);
        if (ps == null) return;
        float s = Math.min(dst.width(), dst.height()) / 224f;
        Matrix m = new Matrix();
        m.setTranslate(-128, -128);
        m.postScale(r.flipX ? -s : s, s);
        m.postTranslate(dst.centerX(), dst.centerY());
        Paint p = new Paint(base);
        p.setAntiAlias(true);
        p.setStyle(Paint.Style.FILL);
        p.setColor(color);
        if (base.getAlpha() < 255) p.setAlpha(Math.round((color >>> 24) * base.getAlpha() / 255f));
        int n = c.save();
        c.concat(m);
        for (Path path : ps) c.drawPath(path, p);
        c.restoreToCount(n);
    }


    private static synchronized List<Path> paths(String icon, boolean fill) {
        String key = icon + (fill ? "/f" : "/r");
        List<Path> l = parsed.get(key);
        if (l != null) return l;
        String[][] d = icons.get(icon);
        if (d == null) return null;
        l = new ArrayList<>();
        for (String s : d[fill ? 1 : 0]) l.add(SvgPath.parse(s));
        parsed.put(key, l);
        return l;
    }
}
