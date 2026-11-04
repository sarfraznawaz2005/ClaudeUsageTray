/*
 * Draws the app's gauge icon: a dark disc with a ring. The ring is filled
 * clockwise from 12 o'clock to `pct` percent in `arc_rgb` (0xRRGGBB).
 * Output: size*size pixels, top-down, BGRA, straight (non-premultiplied) alpha.
 */
#ifndef ICON_RENDER_H
#define ICON_RENDER_H

#include <math.h>

static double ir_clamp01(double v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }

static void render_gauge(unsigned char *bgra, int size, unsigned arc_rgb, double pct)
{
    const double PI2 = 6.283185307179586;
    double c = size / 2.0;
    double R = c - 0.5;           /* disc radius */
    double rc = R * 0.60;         /* ring center radius */
    double half = R * 0.20;       /* half ring thickness */
    double frac = ir_clamp01(pct / 100.0);
    int x, y;
    if (half < 1.0) half = 1.0;
    for (y = 0; y < size; y++) {
        for (x = 0; x < size; x++) {
            double dx = x + 0.5 - c, dy = y + 0.5 - c;
            double r = sqrt(dx * dx + dy * dy);
            double disc = ir_clamp01(R - r + 0.5);
            double ring = ir_clamp01(half - fabs(r - rc) + 0.5);
            double ang = atan2(dx, -dy); /* 0 at top, clockwise */
            double cr = 0x26, cg = 0x26, cb = 0x26; /* disc */
            double tr, tg, tb;
            unsigned char *p = bgra + ((size_t)y * size + x) * 4;
            if (ang < 0) ang += PI2;
            if (ang / PI2 <= frac && frac > 0) {
                tr = (arc_rgb >> 16) & 0xFF; tg = (arc_rgb >> 8) & 0xFF; tb = arc_rgb & 0xFF;
            } else {
                tr = 0x55; tg = 0x55; tb = 0x55; /* empty track */
            }
            cr += (tr - cr) * ring; cg += (tg - cg) * ring; cb += (tb - cb) * ring;
            p[0] = (unsigned char)(cb + 0.5);
            p[1] = (unsigned char)(cg + 0.5);
            p[2] = (unsigned char)(cr + 0.5);
            p[3] = (unsigned char)(disc * 255 + 0.5);
        }
    }
}

#endif
