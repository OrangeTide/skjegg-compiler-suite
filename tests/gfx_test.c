/* gfx_test.c : host unit test for the shared software framebuffer skjgfx.c.
 * Runs on the host compiler with no cross toolchain or deno, so the geometry is
 * guarded even where the wasm/deno end-to-end check (check-canvas-gfx) is
 * skipped. */
#include "skjgfx.h"

#include <stdio.h>

#define W 32
#define H 24

static unsigned buf[W * H];
static SkjGfx g;
static int fails = 0;

static void
check(int cond, const char *what)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", what);
        fails++;
    }
}

static unsigned
at(int x, int y)
{
    return buf[y * W + x];
}

int
main(void)
{
    unsigned bg = skj_gfx_rgb(0, 0, 0);
    unsigned red = skj_gfx_rgb(255, 0, 0);
    unsigned grn = skj_gfx_rgb(0, 255, 0);
    int x, y, count;

    skj_gfx_init(&g, buf, W, H);

    /* Byte order: rgb(1,2,3) packs as 0xAABBGGRR = 0xff030201. */
    check(skj_gfx_rgb(1, 2, 3) == 0xff030201u, "rgb byte order");
    check(skj_gfx_rgba(1, 2, 3, 4) == 0x04030201u, "rgba byte order");

    /* Clear fills every pixel. */
    skj_gfx_clear(&g, bg);
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++)
            if (at(x, y) != bg)
                goto clear_bad;
    goto clear_ok;
clear_bad:
    check(0, "clear uniform");
clear_ok:

    /* pset in bounds writes; out of bounds is a no-op and pget clips to 0. */
    skj_gfx_pset(&g, 5, 6, red);
    check(at(5, 6) == red, "pset in bounds");
    skj_gfx_pset(&g, -1, 0, red);
    skj_gfx_pset(&g, W, 0, red);
    skj_gfx_pset(&g, 0, H, red);
    check(skj_gfx_pget(&g, 5, 6) == red, "pget in bounds");
    check(skj_gfx_pget(&g, -1, 0) == 0, "pget clips low");
    check(skj_gfx_pget(&g, W, H) == 0, "pget clips high");

    /* A diagonal line hits both endpoints; a clipped line does not crash. */
    skj_gfx_clear(&g, bg);
    skj_gfx_line(&g, 0, 0, 10, 10, grn);
    check(at(0, 0) == grn && at(10, 10) == grn && at(5, 5) == grn, "line body");
    skj_gfx_line(&g, -20, -20, W + 20, H + 20, grn); /* mostly off-screen */
    check(at(0, 0) == grn, "line clipped endpoint");

    /* Rect outline: corners set, interior untouched. */
    skj_gfx_clear(&g, bg);
    skj_gfx_rect(&g, 4, 4, 8, 6, red);
    check(at(4, 4) == red && at(11, 4) == red && at(4, 9) == red &&
          at(11, 9) == red, "rect corners");
    check(at(7, 7) == bg, "rect interior empty");

    /* Fill rect: interior set; a pixel just outside is not. */
    skj_gfx_clear(&g, bg);
    skj_gfx_fill_rect(&g, 4, 4, 8, 6, red);
    check(at(4, 4) == red && at(11, 9) == red && at(7, 7) == red, "fill rect in");
    check(at(12, 4) == bg && at(4, 10) == bg, "fill rect edge");

    /* Fill rect clips an oversize request; every in-bounds pixel ends red. */
    skj_gfx_clear(&g, bg);
    skj_gfx_fill_rect(&g, -5, -5, 100, 100, red);
    count = 0;
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++)
            if (at(x, y) == red)
                count++;
    check(count == W * H, "fill rect clip covers all");

    /* Circle is symmetric about its center on both axes. */
    skj_gfx_clear(&g, bg);
    skj_gfx_circle(&g, 16, 12, 6, grn);
    check(at(16 + 6, 12) == grn && at(16 - 6, 12) == grn &&
          at(16, 12 + 6) == grn && at(16, 12 - 6) == grn, "circle axes");
    check(at(16, 12) == bg, "circle outline hollow");

    /* Fill circle: center set. */
    skj_gfx_clear(&g, bg);
    skj_gfx_fill_circle(&g, 16, 12, 6, grn);
    check(at(16, 12) == grn, "fill circle center");

    /* Blit copies a source rectangle, clipped at the edge. */
    {
        unsigned src[2 * 2] = { red, grn, grn, red };
        skj_gfx_clear(&g, bg);
        skj_gfx_blit(&g, 3, 3, src, 2, 2);
        check(at(3, 3) == red && at(4, 3) == grn && at(3, 4) == grn &&
              at(4, 4) == red, "blit copies");
        skj_gfx_blit(&g, W - 1, 0, src, 2, 2); /* right column off-screen */
        check(at(W - 1, 0) == red, "blit clips edge");
    }

    if (fails == 0)
        printf("all skjgfx tests passed\n");
    else
        printf("%d skjgfx test(s) failed\n", fails);
    return fails ? 1 : 0;
}
