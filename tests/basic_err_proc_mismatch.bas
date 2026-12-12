REM Assigning a PROC(FLOAT) value to a PROC(INT) variable must fail: the
REM signatures differ.
PROC takesf(x AS FLOAT)
ENDPROC
DIM f AS PROC(INT)
f = @takesf
END
