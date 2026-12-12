/* canvas2d.c : the CanvasRenderingContext2D-style engine (include/canvas2d.h).

   A single retained drawing context over the shared software framebuffer
   (skjgfx), plus the host-driven animation loop. The engine owns the exported
   skj_frame the run worker calls and dispatches it to a requestAnimationFrame
   callback, so a program in any language draws without owning the framebuffer
   or the frame export. It calls the wasm-only present import, so it is a
   playground surface, not a general-target library. */

#include "canvas2d.h"

#include "skjcanvas.h"
#include "skjgfx.h"

/* The maximum drawing surface.  The framebuffer is a static buffer of this
   size, and (until the WASM backend emits a zero-initialized static as reserved
   memory rather than a stored zero data segment) its bytes land in every canvas
   module, so the cap is kept modest to keep module size down.  480x360 covers
   the playground samples with room to spare. */
#define MAXW 480
#define MAXH 360
#define MAXPTS 4096

static unsigned fb[MAXW * MAXH];
static SkjGfx g;
static int gw, gh;
static unsigned fill_col = 0xffffffffu;    /* opaque white */
static unsigned stroke_col = 0xffffffffu;
static double line_w = 1.0;

/* The current path: one subpath of points, with the start remembered for a
   close. moveTo starts a fresh subpath (one subpath is enough for the subset). */
static double px[MAXPTS];
static double py[MAXPTS];
static int npts;
static double startx, starty;

/* The animation callback scheduled for the next frame, and whether a still
   image has already been shown once. */
static c2d_frame_fn pending;
static int presented;

/****************************************************************
 * A compact sin/cos for arc sampling (the C runtime has no libm).
 * Reduce to [-pi/4, pi/4] by quarter-turns, then a short Taylor series.
 ****************************************************************/

#define PI 3.14159265358979323846
#define HALF_PI (PI / 2.0)

static double
poly_sin(double r)
{
    double r2 = r * r;
    return r * (1.0 + r2 * (-1.0 / 6.0 + r2 * (1.0 / 120.0 + r2 * (-1.0 / 5040.0))));
}

static double
poly_cos(double r)
{
    double r2 = r * r;
    return 1.0 + r2 * (-0.5 + r2 * (1.0 / 24.0 + r2 * (-1.0 / 720.0 + r2 * (1.0 / 40320.0))));
}

static void
sincos(double x, double *s, double *c)
{
    long long k = (long long)(x / HALF_PI + (x < 0 ? -0.5 : 0.5));
    double r = x - (double)k * HALF_PI;
    double sr = poly_sin(r);
    double cr = poly_cos(r);

    switch (((int)(k % 4) + 4) % 4) {
    case 0: *s = sr;  *c = cr;  break;
    case 1: *s = cr;  *c = -sr; break;
    case 2: *s = -sr; *c = -cr; break;
    default: *s = -cr; *c = sr; break;
    }
}

/****************************************************************
 * Context setup and state
 ****************************************************************/

void
c2d_screen(int w, int h)
{
    if (w < 1)
        w = 1;
    if (h < 1)
        h = 1;
    if (w > MAXW)
        w = MAXW;
    if (h > MAXH)
        h = MAXH;
    gw = w;
    gh = h;
    skj_gfx_init(&g, fb, gw, gh);
    skj_gfx_clear(&g, 0);       /* transparent, like a fresh web canvas */
    presented = 0;
}

int
c2d_width(void)
{
    return gw;
}

int
c2d_height(void)
{
    return gh;
}

void
c2d_fill_style(int r, int gc, int b, int a)
{
    fill_col = skj_gfx_rgba((unsigned)r, (unsigned)gc, (unsigned)b, (unsigned)a);
}

void
c2d_stroke_style(int r, int gc, int b, int a)
{
    stroke_col = skj_gfx_rgba((unsigned)r, (unsigned)gc, (unsigned)b, (unsigned)a);
}

void
c2d_line_width(double w)
{
    line_w = w;
}

/****************************************************************
 * Rectangles
 ****************************************************************/

void
c2d_clear_rect(int x, int y, int w, int h)
{
    skj_gfx_fill_rect(&g, x, y, w, h, 0);
}

void
c2d_fill_rect(int x, int y, int w, int h)
{
    skj_gfx_fill_rect(&g, x, y, w, h, fill_col);
}

void
c2d_stroke_rect(int x, int y, int w, int h)
{
    skj_gfx_rect(&g, x, y, w, h, stroke_col);
}

/****************************************************************
 * Paths
 ****************************************************************/

void
c2d_begin_path(void)
{
    npts = 0;
}

static void
add_point(double x, double y)
{
    if (npts < MAXPTS) {
        px[npts] = x;
        py[npts] = y;
        npts++;
    }
}

void
c2d_move_to(double x, double y)
{
    npts = 0;
    startx = x;
    starty = y;
    add_point(x, y);
}

void
c2d_line_to(double x, double y)
{
    if (npts == 0) {
        startx = x;
        starty = y;
    }
    add_point(x, y);
}

void
c2d_close_path(void)
{
    add_point(startx, starty);
}

void
c2d_arc(double x, double y, double r, double a0, double a1)
{
    int segs, i;
    double span = a1 - a0;
    double step, s, c;

    if (span < 0)
        span = -span;
    segs = (int)(span * 16.0) + 2;      /* ~16 segments per radian */
    if (segs > 256)
        segs = 256;
    step = (a1 - a0) / (double)segs;
    for (i = 0; i <= segs; i++) {
        sincos(a0 + step * (double)i, &s, &c);
        add_point(x + c * r, y + s * r);
    }
}

void
c2d_stroke(void)
{
    int i;

    for (i = 1; i < npts; i++)
        skj_gfx_line(&g, (int)px[i - 1], (int)py[i - 1],
                     (int)px[i], (int)py[i], stroke_col);
}

/* Scanline-fill the current path as one closed polygon, even-odd rule. */
void
c2d_fill(void)
{
    double ymin, ymax;
    int y, i, n;
    double xs[MAXPTS];

    if (npts < 3)
        return;
    ymin = ymax = py[0];
    for (i = 1; i < npts; i++) {
        if (py[i] < ymin)
            ymin = py[i];
        if (py[i] > ymax)
            ymax = py[i];
    }
    if (ymin < 0)
        ymin = 0;
    if (ymax > gh - 1)
        ymax = gh - 1;
    for (y = (int)ymin; y <= (int)ymax; y++) {
        double yc = (double)y + 0.5;
        int j;

        n = 0;
        /* edge (i-1, i), plus the closing edge (npts-1, 0) */
        for (i = 0; i < npts; i++) {
            int a = i == 0 ? npts - 1 : i - 1;
            double y0 = py[a], y1 = py[i];
            double x0 = px[a], x1 = px[i];
            if ((y0 <= yc && y1 > yc) || (y1 <= yc && y0 > yc)) {
                double t = (yc - y0) / (y1 - y0);
                if (n < MAXPTS)
                    xs[n++] = x0 + t * (x1 - x0);
            }
        }
        /* insertion sort the crossings, then fill the spans between pairs */
        for (i = 1; i < n; i++) {
            double v = xs[i];
            j = i - 1;
            while (j >= 0 && xs[j] > v) {
                xs[j + 1] = xs[j];
                j--;
            }
            xs[j + 1] = v;
        }
        for (i = 0; i + 1 < n; i += 2)
            skj_gfx_hline(&g, (int)xs[i], (int)xs[i + 1], y, fill_col);
    }
}

/****************************************************************
 * Text (stub), blit, present, animation
 ****************************************************************/

void
c2d_fill_text(const char *s, int x, int y)
{
    (void)s;
    (void)x;
    (void)y;
    /* No bitmap font yet; a no-op so calling code still runs. */
}

void
c2d_put_image(int x, int y, const unsigned *rgba, int w, int h)
{
    skj_gfx_blit(&g, x, y, rgba, w, h);
}

void
c2d_present(void)
{
    skj_present(fb, gw, gh);
    presented = 1;
}

void
c2d_request_frame(c2d_frame_fn cb)
{
    pending = cb;
}

/* The host-driven frame entry. Exported (link with --export-if-defined
   skj_frame). With a callback scheduled, run it and auto-present, continuing
   while it schedules another frame; with none, present the current surface once
   (a still image) and stop. */
int
skj_frame(double t_ms)
{
    c2d_frame_fn cb = pending;

    pending = 0;
    if (!cb) {
        c2d_present();
        return 0;
    }
    cb(t_ms);
    c2d_present();
    return pending ? 1 : 0;
}
