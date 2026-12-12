/* canvas-frame.c - exercise the canvas animation loop (increment 2): the host
 * drives skj_frame(t) each tick, the guest reads input through skj_poll_event
 * and presents a framebuffer, and returns 0 to end the loop.  Compiled to wasm,
 * linked with --export-if-defined skj_frame, and run under deno by
 * canvas-frame-check.js.  main() sets the background; skj_frame draws a 16x16
 * box that walks right, and stops (returns 0) once a key-down event arrives. */
#include <skjcanvas.h>

#define W 64
#define H 48

static unsigned fb[W * H];
static int x = 0;
static int frames = 0;
static int stopped = 0;

static void
clear(unsigned c)
{
    int i;
    for (i = 0; i < W * H; i++)
        fb[i] = c;
}

int
main(void)
{
    clear(skj_rgba(10, 12, 20, 255));
    return 0;
}

int
skj_frame(double t)
{
    SkjEvent e;
    (void)t;
    while (skj_poll_event(&e)) {
        if (e.type == SKJ_EV_KEY_DOWN)
            stopped = 1;
    }
    if (stopped)
        return 0;
    clear(skj_rgba(10, 12, 20, 255));
    {
        int j, i;
        for (j = 0; j < 16; j++)
            for (i = 0; i < 16; i++) {
                int px = x + i, py = 8 + j;
                if (px >= 0 && px < W && py >= 0 && py < H)
                    fb[py * W + px] = skj_rgba(90, 200, 255, 255);
            }
    }
    skj_present(fb, W, H);
    x = (x + 2) % W;
    frames++;
    return 1;
}
