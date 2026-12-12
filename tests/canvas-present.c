/* canvas-present.c : fixture for check-canvas-present.  It fills a small RGBA
 * gradient and presents it, so the test can assert the host received the exact
 * framebuffer through the skj_canvas.present import. */
#include <skjcanvas.h>

#define W 64
#define H 48
static unsigned fb[W * H];

int
main(void)
{
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            fb[y * W + x] = skj_rgba((unsigned)(x * 4), (unsigned)(y * 5), 128u, 255u);
    skj_present(fb, W, H);
    return 0;
}
