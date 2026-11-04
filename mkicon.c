/* Build-time tool: writes the app icon (multi-size .ico) to the path in argv[1]. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "icon_render.h"

#define APP_ARC_RGB 0xD97757u
#define APP_ARC_PCT 75.0

static void put16(FILE *f, unsigned v) { fputc(v & 0xFF, f); fputc((v >> 8) & 0xFF, f); }
static void put32(FILE *f, unsigned v) { put16(f, v & 0xFFFF); put16(f, v >> 16); }

int main(int argc, char **argv)
{
    static const int sizes[] = { 16, 20, 24, 32, 40, 48, 64, 256 };
    const int n = (int)(sizeof sizes / sizeof sizes[0]);
    unsigned offset = 6 + 16 * n;
    FILE *f;
    int i, y;

    if (argc != 2) { fprintf(stderr, "usage: mkicon out.ico\n"); return 1; }
    f = fopen(argv[1], "wb");
    if (!f) { perror(argv[1]); return 1; }

    put16(f, 0); put16(f, 1); put16(f, (unsigned)n);
    for (i = 0; i < n; i++) {
        int s = sizes[i];
        unsigned mask_row = ((s + 31) / 32) * 4;
        unsigned bytes = 40 + (unsigned)(s * s * 4) + mask_row * s;
        fputc(s >= 256 ? 0 : s, f); fputc(s >= 256 ? 0 : s, f);
        fputc(0, f); fputc(0, f);
        put16(f, 1); put16(f, 32);
        put32(f, bytes); put32(f, offset);
        offset += bytes;
    }
    for (i = 0; i < n; i++) {
        int s = sizes[i];
        unsigned mask_row = ((s + 31) / 32) * 4;
        unsigned char *px = malloc((size_t)s * s * 4);
        if (!px) { fclose(f); return 1; }
        render_gauge(px, s, APP_ARC_RGB, APP_ARC_PCT);
        put32(f, 40); put32(f, (unsigned)s); put32(f, (unsigned)s * 2);
        put16(f, 1); put16(f, 32); put32(f, 0);
        put32(f, (unsigned)(s * s * 4)); put32(f, 0); put32(f, 0); put32(f, 0); put32(f, 0);
        for (y = s - 1; y >= 0; y--) fwrite(px + (size_t)y * s * 4, 1, (size_t)s * 4, f); /* bottom-up */
        for (y = 0; y < s; y++) { unsigned k; for (k = 0; k < mask_row; k++) fputc(0, f); } /* AND mask */
        free(px);
    }
    fclose(f);
    return 0;
}
