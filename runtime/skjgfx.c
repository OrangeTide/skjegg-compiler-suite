/* skjgfx.c : the shared software framebuffer (include/skjgfx.h).

   Pure pixel math on a caller-owned RGBA8888 buffer, with no host imports and
   no libc calls, so it links on every target and into every language's canvas
   surface. A program shows the result with skj_present from <skjcanvas.h>. */

#include "skjgfx.h"

/* Clamp a color channel to a byte. */
static unsigned
chan(unsigned v)
{
    return v & 0xffu;
}

void
skj_gfx_init(SkjGfx *g, unsigned *pixels, int w, int h)
{
    g->px = pixels;
    g->w = w;
    g->h = h;
}

unsigned
skj_gfx_rgba(unsigned r, unsigned g, unsigned b, unsigned a)
{
    return chan(r) | (chan(g) << 8) | (chan(b) << 16) | (chan(a) << 24);
}

unsigned
skj_gfx_rgb(unsigned r, unsigned g, unsigned b)
{
    return skj_gfx_rgba(r, g, b, 255);
}

void
skj_gfx_clear(SkjGfx *g, unsigned rgba)
{
    int n = g->w * g->h;
    int i;

    for (i = 0; i < n; i++)
        g->px[i] = rgba;
}

void
skj_gfx_pset(SkjGfx *g, int x, int y, unsigned rgba)
{
    if (x >= 0 && x < g->w && y >= 0 && y < g->h)
        g->px[y * g->w + x] = rgba;
}

unsigned
skj_gfx_pget(const SkjGfx *g, int x, int y)
{
    if (x >= 0 && x < g->w && y >= 0 && y < g->h)
        return g->px[y * g->w + x];
    return 0;
}

void
skj_gfx_hline(SkjGfx *g, int x0, int x1, int y, unsigned rgba)
{
    int x;

    if (y < 0 || y >= g->h)
        return;
    if (x0 > x1) {
        int t = x0;
        x0 = x1;
        x1 = t;
    }
    if (x0 < 0)
        x0 = 0;
    if (x1 >= g->w)
        x1 = g->w - 1;
    for (x = x0; x <= x1; x++)
        g->px[y * g->w + x] = rgba;
}

void
skj_gfx_vline(SkjGfx *g, int x, int y0, int y1, unsigned rgba)
{
    int y;

    if (x < 0 || x >= g->w)
        return;
    if (y0 > y1) {
        int t = y0;
        y0 = y1;
        y1 = t;
    }
    if (y0 < 0)
        y0 = 0;
    if (y1 >= g->h)
        y1 = g->h - 1;
    for (y = y0; y <= y1; y++)
        g->px[y * g->w + x] = rgba;
}

void
skj_gfx_line(SkjGfx *g, int x0, int y0, int x1, int y1, unsigned rgba)
{
    int dx = x1 - x0;
    int dy = y1 - y0;
    int sx = dx < 0 ? -1 : 1;
    int sy = dy < 0 ? -1 : 1;
    int err, e2;

    if (dx < 0)
        dx = -dx;
    if (dy < 0)
        dy = -dy;
    err = (dx > dy ? dx : -dy) / 2;
    for (;;) {
        skj_gfx_pset(g, x0, y0, rgba);
        if (x0 == x1 && y0 == y1)
            break;
        e2 = err;
        if (e2 > -dx) {
            err -= dy;
            x0 += sx;
        }
        if (e2 < dy) {
            err += dx;
            y0 += sy;
        }
    }
}

void
skj_gfx_rect(SkjGfx *g, int x, int y, int w, int h, unsigned rgba)
{
    if (w <= 0 || h <= 0)
        return;
    skj_gfx_hline(g, x, x + w - 1, y, rgba);
    skj_gfx_hline(g, x, x + w - 1, y + h - 1, rgba);
    skj_gfx_vline(g, x, y, y + h - 1, rgba);
    skj_gfx_vline(g, x + w - 1, y, y + h - 1, rgba);
}

void
skj_gfx_fill_rect(SkjGfx *g, int x, int y, int w, int h, unsigned rgba)
{
    int row;

    if (w <= 0 || h <= 0)
        return;
    for (row = y; row < y + h; row++)
        skj_gfx_hline(g, x, x + w - 1, row, rgba);
}

void
skj_gfx_circle(SkjGfx *g, int cx, int cy, int r, unsigned rgba)
{
    int x = r;
    int y = 0;
    int err = 1 - r;

    if (r < 0)
        return;
    while (x >= y) {
        skj_gfx_pset(g, cx + x, cy + y, rgba);
        skj_gfx_pset(g, cx + y, cy + x, rgba);
        skj_gfx_pset(g, cx - y, cy + x, rgba);
        skj_gfx_pset(g, cx - x, cy + y, rgba);
        skj_gfx_pset(g, cx - x, cy - y, rgba);
        skj_gfx_pset(g, cx - y, cy - x, rgba);
        skj_gfx_pset(g, cx + y, cy - x, rgba);
        skj_gfx_pset(g, cx + x, cy - y, rgba);
        y++;
        if (err < 0) {
            err += 2 * y + 1;
        } else {
            x--;
            err += 2 * (y - x) + 1;
        }
    }
}

void
skj_gfx_fill_circle(SkjGfx *g, int cx, int cy, int r, unsigned rgba)
{
    int x = r;
    int y = 0;
    int err = 1 - r;

    if (r < 0)
        return;
    while (x >= y) {
        skj_gfx_hline(g, cx - x, cx + x, cy + y, rgba);
        skj_gfx_hline(g, cx - x, cx + x, cy - y, rgba);
        skj_gfx_hline(g, cx - y, cx + y, cy + x, rgba);
        skj_gfx_hline(g, cx - y, cx + y, cy - x, rgba);
        y++;
        if (err < 0) {
            err += 2 * y + 1;
        } else {
            x--;
            err += 2 * (y - x) + 1;
        }
    }
}

void
skj_gfx_blit(SkjGfx *g, int dx, int dy, const unsigned *src, int sw, int sh)
{
    int sy, sx;

    for (sy = 0; sy < sh; sy++) {
        int y = dy + sy;
        if (y < 0 || y >= g->h)
            continue;
        for (sx = 0; sx < sw; sx++) {
            int x = dx + sx;
            if (x < 0 || x >= g->w)
                continue;
            g->px[y * g->w + x] = src[sy * sw + sx];
        }
    }
}
