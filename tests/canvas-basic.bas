REM canvas-basic.bas - draw and animate through the BASIC `Canvas` module, the
REM surface over the Canvas-2D engine. It draws the same scene as
REM tests/canvas2d.c so the one checker (canvas2d-check.js) validates both: a
REM black background, a red rectangle, and a green triangle via the path API,
REM animated with RequestFrame for three frames. This guards the whole BASIC
REM chain: the module resolves through IMPORT, its EXTERNAL routines reach the C
REM engine, a BASIC procedure value drives the requestAnimationFrame loop, and
REM the engine's skj_frame export survives the link.
IMPORT Canvas

DIM frames AS INT

PROC Draw(t AS FLOAT)
  Canvas.FillStyle(0, 0, 0, 255)
  Canvas.FillRect(0, 0, 64, 48)         REM black background
  Canvas.FillStyle(255, 0, 0, 255)
  Canvas.FillRect(10, 10, 20, 15)       REM red rectangle
  Canvas.BeginPath()
  Canvas.MoveTo(40, 5)
  Canvas.LineTo(55, 5)
  Canvas.LineTo(47, 20)
  Canvas.ClosePath()
  Canvas.FillStyle(0, 255, 0, 255)
  Canvas.Fill()                         REM green triangle
  frames = frames + 1
  IF frames < 3 THEN Canvas.RequestFrame(@Draw)   REM run three frames total
ENDPROC

frames = 0
Canvas.Screen(64, 48)
Canvas.RequestFrame(@Draw)
