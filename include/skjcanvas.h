/* skjcanvas.h : the playground canvas seam for C programs.
 *
 * A program fills an RGBA8888 framebuffer in its own memory (four bytes per
 * pixel, in order red, green, blue, alpha, row major, top-left origin) and
 * calls skj_present to blit it to the canvas. The host reads the pixels at call
 * time; it never keeps the pointer. See doc/internals/wasm-canvas-abi.md.
 *
 * A program that only draws once calls skj_present from main. An animated
 * program instead exports skj_frame (see below) and the host drives it once per
 * frame, reading input through skj_poll_event. Either way the canvas lives in
 * the "Run in new tab" runner; the in-page runner has no canvas and drops the
 * frame.
 */
#ifndef SKJCANVAS_H
#define SKJCANVAS_H

/* The host import (module skj_canvas, field present): blit a w by h RGBA8888
 * framebuffer at pixels to the canvas. */
extern void __skj_canvas_present(const void *pixels, int w, int h);

/* Pack a color into one RGBA8888 pixel word for a little-endian guest, so a
 * 32-bit store lays the bytes down as red, green, blue, alpha in order. */
static inline unsigned
skj_rgba(unsigned r, unsigned g, unsigned b, unsigned a)
{
    return (r & 0xffu) | ((g & 0xffu) << 8) | ((b & 0xffu) << 16) | ((a & 0xffu) << 24);
}

/* Blit a framebuffer to the canvas. */
static inline void
skj_present(const void *pixels, int w, int h)
{
    __skj_canvas_present(pixels, w, h);
}

/* ---- animation and input (the host-driven frame loop) ----
 *
 * An animated program defines and exports a frame callback:
 *
 *     int skj_frame(double t_ms) { ... draw ...; skj_present(...); return 1; }
 *
 * main() does setup and returns; the host then calls skj_frame once per frame
 * until it returns 0 or the tab closes.  Link with
 * --export-if-defined skj_frame (the playground does this), so the host can
 * call it.  t_ms is a monotonic time in milliseconds.
 */

/* A monotonic clock in milliseconds, for frame timing. */
extern double __skj_canvas_now_ms(void);

/* An input event the host queued: see the type codes below.  type is 0 when no
 * event was available. */
typedef struct {
    int type;   /* SKJ_EV_* */
    int code;   /* key code for key events, button index for pointer buttons */
    int x;      /* pointer x in logical (framebuffer) pixels */
    int y;      /* pointer y in logical pixels */
} SkjEvent;

#define SKJ_EV_NONE          0
#define SKJ_EV_KEY_DOWN      1
#define SKJ_EV_KEY_UP        2
#define SKJ_EV_POINTER_MOVE  3
#define SKJ_EV_POINTER_DOWN  4
#define SKJ_EV_POINTER_UP    5

/* The host import (skj_canvas.poll_event): fill *ev with the next queued event
 * and return 1, or return 0 when the queue is empty. */
extern int __skj_canvas_poll_event(void *ev);

static inline double
skj_now_ms(void)
{
    return __skj_canvas_now_ms();
}

/* Dequeue one input event; returns 1 if one was filled in, 0 if none. */
static inline int
skj_poll_event(SkjEvent *ev)
{
    return __skj_canvas_poll_event(ev);
}

#endif
