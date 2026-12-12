REM A BASIC PROC passed as a procedure value to a C routine, which calls it
REM back once per step. This is the host-callback pattern a drawing API's frame
REM loop uses: RequestFrame(@Draw), where the host drives the callback. The
REM callback accumulates into a global; cb_run runs three steps, so the FLOAT
REM parameter crosses the C boundary (a double) each call.
DIM total AS FLOAT

PROC onframe(t AS FLOAT)
    total = total + t
ENDPROC

DECLARE PROC cb_run(cb AS PROC(FLOAT)) EXTERNAL "cb_run"

cb_run(@onframe)
PRINT total
END
