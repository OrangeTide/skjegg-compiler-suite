/* canvas2d_test.c : host unit test for the Canvas-2D engine (canvas2d.c).
 * Stubs the present import to capture the framebuffer, then drives the
 * web-canvas-style API and the requestAnimationFrame loop and asserts the
 * pixels and the loop behavior.  Runs on the host compiler, no deno needed. */
#include "canvas2d.h"

#include <stdio.h>

/* The present import canvas2d.c calls (declared in <skjcanvas.h>); here it
 * captures the last presented frame. */
static unsigned cap[64 * 48];
static int cap_w, cap_h, cap_n;

void
__skj_canvas_present(const void *pixels, int w, int h)
{
    const unsigned *p = pixels;
    int i;

    cap_w = w;
    cap_h = h;
    cap_n++;
    for (i = 0; i < w * h && i < 64 * 48; i++)
        cap[i] = p[i];
}

static unsigned
at(int x, int y)
{
    return cap[y * cap_w + x];
}

static int fails = 0;

static void
check(int cond, const char *what)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", what);
        fails++;
    }
}

/* The host-driven frame entry the engine exports (not part of the user API in
 * <canvas2d.h>, so declared here for the test driver). */
int skj_frame(double t_ms);

/* The animation callback: draw a scene and run three frames total. */
static int frames = 0;

static void
draw(double t)
{
    (void)t;
    c2d_fill_style(0, 0, 0, 255);
    c2d_fill_rect(0, 0, 64, 48);                 /* black background */
    c2d_fill_style(255, 0, 0, 255);
    c2d_fill_rect(10, 10, 20, 15);               /* red rectangle */
    c2d_begin_path();
    c2d_move_to(40, 5);
    c2d_line_to(55, 5);
    c2d_line_to(47, 20);
    c2d_close_path();
    c2d_fill_style(0, 255, 0, 255);
    c2d_fill();                                  /* green triangle */
    frames++;
    if (frames < 3)
        c2d_request_frame(draw);
}

int
main(void)
{
    unsigned red = 0xff0000ffu;    /* rgba(255,0,0,255) */
    unsigned green = 0xff00ff00u;  /* rgba(0,255,0,255) */
    unsigned black = 0xff000000u;
    int cont, i;

    c2d_screen(64, 48);
    check(c2d_width() == 64 && c2d_height() == 48, "screen size");
    c2d_request_frame(draw);

    /* Drive the loop the way the host does. */
    cont = 1;
    for (i = 0; i < 10 && cont; i++)
        cont = skj_frame((double)i * 16.0);

    check(frames == 3, "ran three frames");
    check(cap_n == 3, "presented three frames");
    check(cont == 0, "loop stopped after last frame");
    check(cap_w == 64 && cap_h == 48, "present size");
    check(at(0, 0) == black, "background black");
    check(at(12, 12) == red, "red rect filled");
    check(at(20, 17) == red, "red rect interior");
    check(at(47, 10) == green, "triangle filled");
    check(at(41, 2) == black, "outside triangle untouched");

    if (fails == 0)
        printf("all canvas2d tests passed\n");
    else
        printf("%d canvas2d test(s) failed\n", fails);
    return fails ? 1 : 0;
}
