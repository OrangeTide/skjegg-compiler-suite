{ canvas-pascal.pas - draw and animate through the Pascal `canvas` unit, the
  surface over the Canvas-2D engine.  It draws the same scene as tests/canvas2d.c
  so the one checker (canvas2d-check.js) validates both: a black background, a
  red rectangle, and a green triangle via the path API, animated with
  RequestFrame for three frames.  This guards the whole Pascal chain: the unit
  resolves through `uses`, its wrappers reach the C engine, a Pascal procedure
  value drives the requestAnimationFrame loop, and the engine's skj_frame export
  survives the link. }
program canvasdemo;
uses canvas;
var
  frames: Integer;

procedure Draw(t: Double);
begin
  FillStyle(0, 0, 0, 255);
  FillRect(0, 0, 64, 48);         { black background }
  FillStyle(255, 0, 0, 255);
  FillRect(10, 10, 20, 15);       { red rectangle }
  BeginPath;
  MoveTo(40, 5);
  LineTo(55, 5);
  LineTo(47, 20);
  ClosePath;
  FillStyle(0, 255, 0, 255);
  Fill;                           { green triangle }
  frames := frames + 1;
  if frames < 3 then
    RequestFrame(@Draw);          { run three frames total }
end;

begin
  frames := 0;
  Screen(64, 48);
  RequestFrame(@Draw);
end.
