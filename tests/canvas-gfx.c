/* canvas-gfx.c - draw with the shared software framebuffer <skjgfx.h> and show
 * it with skj_present from <skjcanvas.h>.  Exercises the increment-3 library
 * end to end: the linker must pull skjgfx from the C archive, the geometry must
 * land the right pixels, and present must carry the buffer to the host.  The
 * checker (canvas-gfx-check.js) asserts the exact pixels below. */
#include <skjcanvas.h>
#include <skjgfx.h>

#define W 64
#define H 48

static unsigned fb[W * H];

int
main(void)
{
    SkjGfx g;
    unsigned bg = skj_gfx_rgb(10, 12, 20);
    unsigned red = skj_gfx_rgb(200, 40, 40);
    unsigned white = skj_gfx_rgb(255, 255, 255);

    skj_gfx_init(&g, fb, W, H);
    skj_gfx_clear(&g, bg);
    skj_gfx_fill_rect(&g, 8, 8, 16, 16, red);      /* (12,12) inside */
    skj_gfx_line(&g, 0, 40, W - 1, 40, white);     /* row 40 all white */
    skj_gfx_circle(&g, 40, 20, 8, white);          /* (48,20) on the rim */
    skj_present(fb, W, H);
    return 0;
}
