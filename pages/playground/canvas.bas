REM canvas : a BASIC surface over the playground Canvas-2D engine (canvas2d.c,
REM <canvas2d.h>), in the web CanvasRenderingContext2D spirit.
REM
REM A program imports this module, sizes the surface with Screen, draws with the
REM fill and path calls, and animates by passing a procedure to RequestFrame, the
REM way the web platform uses requestAnimationFrame. The engine owns the
REM framebuffer and the host frame loop; a program never manages either. This is
REM a playground (WASM) surface: the engine calls the host present import, so the
REM module is only useful where that import exists. Each export binds directly to
REM the engine's c2d_* entry point as an EXTERNAL routine.
MODULE Canvas

REM Size the surface in logical pixels (clamped to the engine's maximum).
EXPORT DECLARE PROC Screen(w AS INT, h AS INT) EXTERNAL "c2d_screen"
EXPORT DECLARE FN Width() AS INT EXTERNAL "c2d_width"
EXPORT DECLARE FN Height() AS INT EXTERNAL "c2d_height"

REM The current fill and stroke colors, as r, g, b, a bytes (0..255).
EXPORT DECLARE PROC FillStyle(r AS INT, g AS INT, b AS INT, a AS INT) EXTERNAL "c2d_fill_style"
EXPORT DECLARE PROC StrokeStyle(r AS INT, g AS INT, b AS INT, a AS INT) EXTERNAL "c2d_stroke_style"
EXPORT DECLARE PROC LineWidth(w AS FLOAT) EXTERNAL "c2d_line_width"

REM Rectangles: clear writes transparent, fill and stroke use the current color.
EXPORT DECLARE PROC ClearRect(x AS INT, y AS INT, w AS INT, h AS INT) EXTERNAL "c2d_clear_rect"
EXPORT DECLARE PROC FillRect(x AS INT, y AS INT, w AS INT, h AS INT) EXTERNAL "c2d_fill_rect"
EXPORT DECLARE PROC StrokeRect(x AS INT, y AS INT, w AS INT, h AS INT) EXTERNAL "c2d_stroke_rect"

REM Paths: begin, then MoveTo/LineTo/Arc, then Fill or Stroke.
EXPORT DECLARE PROC BeginPath() EXTERNAL "c2d_begin_path"
EXPORT DECLARE PROC MoveTo(x AS FLOAT, y AS FLOAT) EXTERNAL "c2d_move_to"
EXPORT DECLARE PROC LineTo(x AS FLOAT, y AS FLOAT) EXTERNAL "c2d_line_to"
EXPORT DECLARE PROC ClosePath() EXTERNAL "c2d_close_path"
EXPORT DECLARE PROC Arc(x AS FLOAT, y AS FLOAT, r AS FLOAT, a0 AS FLOAT, a1 AS FLOAT) EXTERNAL "c2d_arc"
EXPORT DECLARE PROC Fill() EXTERNAL "c2d_fill"
EXPORT DECLARE PROC Stroke() EXTERNAL "c2d_stroke"

REM Show the current surface now (for a still image drawn outside the loop).
EXPORT DECLARE PROC Present() EXTERNAL "c2d_present"

REM Schedule a callback to run on the next frame (requestAnimationFrame). The
REM host calls it with a millisecond timestamp; call RequestFrame again from
REM inside it to keep animating.
EXPORT DECLARE PROC RequestFrame(cb AS PROC(FLOAT)) EXTERNAL "c2d_request_frame"
