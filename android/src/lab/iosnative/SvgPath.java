package lab.iosnative;

import android.graphics.Path;

/** SVG path data (all commands, absolute and relative, arcs as cubic Béziers) -> android.graphics.Path. */
final class SvgPath {
    private final String s;
    private int i;

    private SvgPath(String s) { this.s = s; }

    static Path parse(String d) { return new SvgPath(d).run(); }

    private void skip() { while (i < s.length() && (s.charAt(i) == ' ' || s.charAt(i) == ',' || s.charAt(i) == '\n' || s.charAt(i) == '\t' || s.charAt(i) == '\r')) i++; }

    private boolean hasNumber() {
        skip();
        if (i >= s.length()) return false;
        char ch = s.charAt(i);
        return (ch >= '0' && ch <= '9') || ch == '-' || ch == '+' || ch == '.';
    }

    private float num() {
        skip();
        int b = i;
        if (i < s.length() && (s.charAt(i) == '-' || s.charAt(i) == '+')) i++;
        boolean dot = false;
        while (i < s.length()) {
            char ch = s.charAt(i);
            if (ch >= '0' && ch <= '9') i++;
            else if (ch == '.' && !dot) { dot = true; i++; }
            else break;
        }
        if (i < s.length() && (s.charAt(i) == 'e' || s.charAt(i) == 'E')) {
            i++;
            if (i < s.length() && (s.charAt(i) == '-' || s.charAt(i) == '+')) i++;
            while (i < s.length() && Character.isDigit(s.charAt(i))) i++;
        }
        if (b == i) throw new IllegalArgumentException("path data: number expected at " + i);
        return Float.parseFloat(s.substring(b, i));
    }

    private boolean flag() { skip(); char ch = s.charAt(i++); if (ch != '0' && ch != '1') throw new IllegalArgumentException("path data: arc flag expected at " + (i - 1)); return ch == '1'; }

    private Path run() {
        Path p = new Path();
        float x = 0, y = 0, sx = 0, sy = 0, cx = 0, cy = 0;   // current, subpath start, last control point
        char prev = ' ';
        char cmd = ' ';
        while (true) {
            skip();
            if (i >= s.length()) break;
            char ch = s.charAt(i);
            if (Character.isLetter(ch) && ch != 'e' && ch != 'E') { cmd = ch; i++; }
            else if (cmd == ' ') throw new IllegalArgumentException("path data: command expected at " + i);
            else if (cmd == 'M') cmd = 'L';
            else if (cmd == 'm') cmd = 'l';
            boolean rel = Character.isLowerCase(cmd);
            float ox = rel ? x : 0, oy = rel ? y : 0;
            switch (Character.toUpperCase(cmd)) {
                case 'M': x = ox + num(); y = oy + num(); p.moveTo(x, y); sx = x; sy = y; break;
                case 'L': x = ox + num(); y = oy + num(); p.lineTo(x, y); break;
                case 'H': x = ox + num(); p.lineTo(x, y); break;
                case 'V': y = (rel ? y : 0) + num(); p.lineTo(x, y); break;
                case 'C': {
                    float x1 = ox + num(), y1 = oy + num(), x2 = ox + num(), y2 = oy + num(), ex = ox + num(), ey = oy + num();
                    p.cubicTo(x1, y1, x2, y2, ex, ey); cx = x2; cy = y2; x = ex; y = ey; break;
                }
                case 'S': {
                    boolean after = "CcSs".indexOf(prev) >= 0;
                    float x1 = after ? 2 * x - cx : x, y1 = after ? 2 * y - cy : y;
                    float x2 = ox + num(), y2 = oy + num(), ex = ox + num(), ey = oy + num();
                    p.cubicTo(x1, y1, x2, y2, ex, ey); cx = x2; cy = y2; x = ex; y = ey; break;
                }
                case 'Q': {
                    float x1 = ox + num(), y1 = oy + num(), ex = ox + num(), ey = oy + num();
                    p.quadTo(x1, y1, ex, ey); cx = x1; cy = y1; x = ex; y = ey; break;
                }
                case 'T': {
                    boolean after = "QqTt".indexOf(prev) >= 0;
                    float x1 = after ? 2 * x - cx : x, y1 = after ? 2 * y - cy : y;
                    float ex = ox + num(), ey = oy + num();
                    p.quadTo(x1, y1, ex, ey); cx = x1; cy = y1; x = ex; y = ey; break;
                }
                case 'A': {
                    float rx = num(), ry = num(), rot = num();
                    boolean large = flag(), sweep = flag();
                    float ex = ox + num(), ey = oy + num();
                    arc(p, x, y, rx, ry, rot, large, sweep, ex, ey);
                    x = ex; y = ey; break;
                }
                case 'Z': p.close(); x = sx; y = sy; break;
                default: throw new IllegalArgumentException("path data: command " + cmd);
            }
            prev = cmd;
            if (Character.toUpperCase(cmd) == 'Z') { cmd = ' '; prev = 'Z'; }
        }
        return p;
    }

    /** An elliptical arc from (x0, y0) to (x, y) (SVG's endpoint form, implementation notes F.6) as cubic Béziers. */
    private static void arc(Path p, float x0, float y0, float rx, float ry, float rotDeg, boolean large, boolean sweep, float x, float y) {
        if (x0 == x && y0 == y) return;
        rx = Math.abs(rx); ry = Math.abs(ry);
        if (rx == 0 || ry == 0) { p.lineTo(x, y); return; }
        double phi = Math.toRadians(rotDeg), cos = Math.cos(phi), sin = Math.sin(phi);
        double dx = (x0 - x) / 2.0, dy = (y0 - y) / 2.0;
        double x1 = cos * dx + sin * dy, y1 = -sin * dx + cos * dy;
        double l = x1 * x1 / (rx * rx) + y1 * y1 / (ry * ry);
        if (l > 1) { double k = Math.sqrt(l); rx *= k; ry *= k; }
        double num = rx * rx * ry * ry - rx * rx * y1 * y1 - ry * ry * x1 * x1, den = rx * rx * y1 * y1 + ry * ry * x1 * x1;
        double co = Math.sqrt(Math.max(0, num / den)) * (large == sweep ? -1 : 1);
        double cxp = co * rx * y1 / ry, cyp = -co * ry * x1 / rx;
        double cx = cos * cxp - sin * cyp + (x0 + x) / 2.0, cy = sin * cxp + cos * cyp + (y0 + y) / 2.0;
        double t1 = angle(1, 0, (x1 - cxp) / rx, (y1 - cyp) / ry);
        double dt = angle((x1 - cxp) / rx, (y1 - cyp) / ry, (-x1 - cxp) / rx, (-y1 - cyp) / ry);
        if (!sweep && dt > 0) dt -= 2 * Math.PI; else if (sweep && dt < 0) dt += 2 * Math.PI;
        int n = (int) Math.ceil(Math.abs(dt) / (Math.PI / 2));
        double step = dt / n, k = 4.0 / 3.0 * Math.tan(step / 4);
        double t = t1;
        for (int s = 0; s < n; s++) {
            double c1 = Math.cos(t), s1 = Math.sin(t), c2 = Math.cos(t + step), s2 = Math.sin(t + step);
            double ax = c1 - k * s1, ay = s1 + k * c1, bx = c2 + k * s2, by = s2 - k * c2;
            p.cubicTo(
                (float) (cx + rx * cos * ax - ry * sin * ay), (float) (cy + rx * sin * ax + ry * cos * ay),
                (float) (cx + rx * cos * bx - ry * sin * by), (float) (cy + rx * sin * bx + ry * cos * by),
                (float) (cx + rx * cos * c2 - ry * sin * s2), (float) (cy + rx * sin * c2 + ry * cos * s2));
            t += step;
        }
    }

    private static double angle(double ux, double uy, double vx, double vy) {
        return Math.atan2(ux * vy - uy * vx, ux * vx + uy * vy);
    }
}
