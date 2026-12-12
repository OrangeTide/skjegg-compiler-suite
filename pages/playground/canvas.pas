{ canvas : a Pascal surface over the playground Canvas-2D engine (canvas2d.c,
  <canvas2d.h>), in the web CanvasRenderingContext2D spirit.

  A program `uses canvas`, sizes the surface with Screen, draws with the fill
  and path calls, and animates by passing a procedure to RequestFrame, the way
  the web platform uses requestAnimationFrame.  The engine owns the framebuffer
  and the host frame loop; a program never manages either.  This is a playground
  (WASM) surface: the engine calls the host present import, so the unit is only
  useful where that import exists.  The interface names are thin wrappers over
  the engine's c2d_* entry points, which the unit's implementation imports. }
unit canvas;

interface

type
  { A frame callback: the host calls it once per frame with a millisecond
    timestamp.  Pass @yourproc to RequestFrame, and call RequestFrame again from
    inside it to keep animating, exactly like the web requestAnimationFrame. }
  FrameProc = procedure(t: Double);

{ Size the surface in logical pixels (clamped to the engine's maximum). }
procedure Screen(w, h: Integer);
function Width: Integer;
function Height: Integer;

{ The current fill and stroke colors, as r, g, b, a bytes (0..255). }
procedure FillStyle(r, g, b, a: Integer);
procedure StrokeStyle(r, g, b, a: Integer);
procedure LineWidth(w: Double);

{ Rectangles: clear writes transparent, fill and stroke use the current color. }
procedure ClearRect(x, y, w, h: Integer);
procedure FillRect(x, y, w, h: Integer);
procedure StrokeRect(x, y, w, h: Integer);

{ Paths: begin, then moveTo/lineTo/arc, then fill or stroke. }
procedure BeginPath;
procedure MoveTo(x, y: Double);
procedure LineTo(x, y: Double);
procedure ClosePath;
procedure Arc(x, y, r, a0, a1: Double);
procedure Fill;
procedure Stroke;

{ Show the current surface now (for a still image drawn outside the loop). }
procedure Present;

{ Schedule cb to run on the next frame (requestAnimationFrame). }
procedure RequestFrame(cb: FrameProc);

implementation

{ The engine entry points (runtime/canvas2d.c), imported as C routines. }
procedure c2d_screen(w, h: Integer); cdecl; external;
function c2d_width: Integer; cdecl; external;
function c2d_height: Integer; cdecl; external;
procedure c2d_fill_style(r, g, b, a: Integer); cdecl; external;
procedure c2d_stroke_style(r, g, b, a: Integer); cdecl; external;
procedure c2d_line_width(w: Double); cdecl; external;
procedure c2d_clear_rect(x, y, w, h: Integer); cdecl; external;
procedure c2d_fill_rect(x, y, w, h: Integer); cdecl; external;
procedure c2d_stroke_rect(x, y, w, h: Integer); cdecl; external;
procedure c2d_begin_path; cdecl; external;
procedure c2d_move_to(x, y: Double); cdecl; external;
procedure c2d_line_to(x, y: Double); cdecl; external;
procedure c2d_close_path; cdecl; external;
procedure c2d_arc(x, y, r, a0, a1: Double); cdecl; external;
procedure c2d_fill; cdecl; external;
procedure c2d_stroke; cdecl; external;
procedure c2d_present; cdecl; external;
procedure c2d_request_frame(cb: FrameProc); cdecl; external;

procedure Screen(w, h: Integer); begin c2d_screen(w, h); end;
function Width: Integer; begin Width := c2d_width; end;
function Height: Integer; begin Height := c2d_height; end;
procedure FillStyle(r, g, b, a: Integer); begin c2d_fill_style(r, g, b, a); end;
procedure StrokeStyle(r, g, b, a: Integer); begin c2d_stroke_style(r, g, b, a); end;
procedure LineWidth(w: Double); begin c2d_line_width(w); end;
procedure ClearRect(x, y, w, h: Integer); begin c2d_clear_rect(x, y, w, h); end;
procedure FillRect(x, y, w, h: Integer); begin c2d_fill_rect(x, y, w, h); end;
procedure StrokeRect(x, y, w, h: Integer); begin c2d_stroke_rect(x, y, w, h); end;
procedure BeginPath; begin c2d_begin_path; end;
procedure MoveTo(x, y: Double); begin c2d_move_to(x, y); end;
procedure LineTo(x, y: Double); begin c2d_line_to(x, y); end;
procedure ClosePath; begin c2d_close_path; end;
procedure Arc(x, y, r, a0, a1: Double); begin c2d_arc(x, y, r, a0, a1); end;
procedure Fill; begin c2d_fill; end;
procedure Stroke; begin c2d_stroke; end;
procedure Present; begin c2d_present; end;
procedure RequestFrame(cb: FrameProc); begin c2d_request_frame(cb); end;

end.
