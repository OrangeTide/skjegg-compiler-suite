/* canvas2d.h : a small CanvasRenderingContext2D-style drawing surface, the
 * shape every playground language's canvas module binds to.
 *
 * It mirrors a subset of the web Canvas 2D context (fillStyle, fillRect,
 * strokeRect, clearRect, a path with moveTo/lineTo/arc, fill and stroke) over
 * the shared software framebuffer <skjgfx.h>, and an animation loop in the
 * requestAnimationFrame spirit: register a callback and the host calls it once
 * per frame, auto-presenting the result. The engine owns the single retained
 * context and the exported skj_frame the host drives, so a program in any
 * language draws without managing the framebuffer or the frame export itself.
 *
 * Unlike <skjgfx.h>, this calls the wasm-only present import, so it is a
 * playground (wasm) surface, not a general-target library. See
 * doc/internals/wasm-canvas-abi.md.
 */
#ifndef CANVAS2D_H
#define CANVAS2D_H

/* Size the drawing surface in logical pixels (clamped to the built-in
 * maximum). Call once before drawing; the size is what present reports. */
void c2d_screen(int w, int h);
int c2d_width(void);
int c2d_height(void);

/* Current fill and stroke colors, as r, g, b, a bytes (0..255), like the web
 * fillStyle/strokeStyle. Default fill is opaque white, stroke opaque white. */
void c2d_fill_style(int r, int g, int b, int a);
void c2d_stroke_style(int r, int g, int b, int a);

/* Stored like the web lineWidth; only a one-pixel stroke is drawn so far, so a
 * wider width is kept but not yet rendered (a stub to be filled in later). */
void c2d_line_width(double w);

/* Rectangles, as the web clearRect/fillRect/strokeRect. clearRect writes fully
 * transparent pixels; the others use the current fill or stroke color. */
void c2d_clear_rect(int x, int y, int w, int h);
void c2d_fill_rect(int x, int y, int w, int h);
void c2d_stroke_rect(int x, int y, int w, int h);

/* Paths, a subset of the web path API. A path is a sequence of points; arc
 * appends a sampled approximation. fill scanline-fills the path as one closed
 * polygon with the fill color; stroke draws the open polyline with the stroke
 * color. */
void c2d_begin_path(void);
void c2d_move_to(double x, double y);
void c2d_line_to(double x, double y);
void c2d_close_path(void);
void c2d_arc(double x, double y, double r, double a0, double a1);
void c2d_fill(void);
void c2d_stroke(void);

/* Text: a stub until a bitmap font lands, so code that calls it still runs. */
void c2d_fill_text(const char *s, int x, int y);

/* Blit raw w by h RGBA8888 pixels with their top-left at (x, y). */
void c2d_put_image(int x, int y, const unsigned *rgba, int w, int h);

/* Show the current surface now (for a still image drawn outside the loop). */
void c2d_present(void);

/* The animation loop, in the requestAnimationFrame spirit: schedule cb to run
 * on the next frame. The host calls it with a millisecond timestamp, the engine
 * auto-presents afterward, and the loop continues as long as the callback
 * schedules another frame (exactly like the web rAF). */
typedef void (*c2d_frame_fn)(double t_ms);
void c2d_request_frame(c2d_frame_fn cb);

#endif /* CANVAS2D_H */
