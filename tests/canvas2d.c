/* canvas2d.c - draw with the Canvas-2D engine <canvas2d.h> and animate with a
 * requestAnimationFrame callback.  Exercises increment 3 end to end through the
 * real chain: the linker pulling canvas2d and skjgfx from the C archive, the
 * function-pointer callback compiled to a wasm call_indirect, the engine's
 * exported skj_frame, and the present import.  canvas2d-check.js drives the
 * loop and asserts the pixels. */
#include <canvas2d.h>

static int frames = 0;

static void
draw(double t)
{
    (void)t;
    c2d_fill_style(0, 0, 0, 255);
    c2d_fill_rect(0, 0, 64, 48);          /* black background */
    c2d_fill_style(255, 0, 0, 255);
    c2d_fill_rect(10, 10, 20, 15);        /* red rectangle */
    c2d_begin_path();
    c2d_move_to(40, 5);
    c2d_line_to(55, 5);
    c2d_line_to(47, 20);
    c2d_close_path();
    c2d_fill_style(0, 255, 0, 255);
    c2d_fill();                           /* green triangle */
    frames++;
    if (frames < 3)
        c2d_request_frame(draw);          /* run three frames total */
}

int
main(void)
{
    c2d_screen(64, 48);
    c2d_request_frame(draw);
    return 0;
}
