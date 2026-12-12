/* skjgfx.h : a small software framebuffer, shared by every language's canvas
 * surface in the playground.
 *
 * The drawing is pure pixel math on a caller-owned RGBA8888 buffer (the pixel
 * layout <skjcanvas.h> documents: four bytes per pixel in order red, green,
 * blue, alpha, row major, top-left origin). It has no host imports, so it links
 * on every target; a program shows the result by handing the same buffer to
 * skj_present from <skjcanvas.h>. One implementation (runtime/skjgfx.c) backs
 * the C, BASIC, and Pascal surfaces; only the surface syntax differs per
 * language. See doc/internals/wasm-canvas-abi.md.
 */
#ifndef SKJGFX_H
#define SKJGFX_H

/* A drawing target: w by h RGBA8888 pixels the caller owns (w*h words). */
typedef struct {
    unsigned *px;
    int w;
    int h;
} SkjGfx;

/* Bind g to a pixel buffer. The buffer is the caller's; skjgfx never frees it
 * and keeps no copy of the pointer beyond the calls made on g. */
void skj_gfx_init(SkjGfx *g, unsigned *pixels, int w, int h);

/* Pack an opaque color (alpha 255) in the <skjcanvas.h> byte order. */
unsigned skj_gfx_rgb(unsigned r, unsigned g, unsigned b);

/* Pack a color with an explicit alpha. */
unsigned skj_gfx_rgba(unsigned r, unsigned g, unsigned b, unsigned a);

/* Fill the whole target with one color. */
void skj_gfx_clear(SkjGfx *g, unsigned rgba);

/* Set one pixel, clipped to the target; out-of-bounds is a no-op. */
void skj_gfx_pset(SkjGfx *g, int x, int y, unsigned rgba);

/* Read one pixel; returns 0 when (x, y) is outside the target. */
unsigned skj_gfx_pget(const SkjGfx *g, int x, int y);

/* A horizontal run from x0 to x1 (either order) at row y, clipped. */
void skj_gfx_hline(SkjGfx *g, int x0, int x1, int y, unsigned rgba);

/* A vertical run from y0 to y1 (either order) at column x, clipped. */
void skj_gfx_vline(SkjGfx *g, int x, int y0, int y1, unsigned rgba);

/* A line from (x0, y0) to (x1, y1), Bresenham, clipped per pixel. */
void skj_gfx_line(SkjGfx *g, int x0, int y0, int x1, int y1, unsigned rgba);

/* The outline of the w by h rectangle whose top-left is (x, y). */
void skj_gfx_rect(SkjGfx *g, int x, int y, int w, int h, unsigned rgba);

/* The filled w by h rectangle whose top-left is (x, y), clipped. */
void skj_gfx_fill_rect(SkjGfx *g, int x, int y, int w, int h, unsigned rgba);

/* The outline of a circle of radius r centered at (cx, cy). */
void skj_gfx_circle(SkjGfx *g, int cx, int cy, int r, unsigned rgba);

/* A filled disc of radius r centered at (cx, cy), clipped. */
void skj_gfx_fill_circle(SkjGfx *g, int cx, int cy, int r, unsigned rgba);

/* Copy an sw by sh RGBA8888 source into g with its top-left at (dx, dy),
 * clipped to the target. The source is opaque: pixels overwrite, no blend. */
void skj_gfx_blit(SkjGfx *g, int dx, int dy, const unsigned *src,
                  int sw, int sh);

#endif /* SKJGFX_H */
