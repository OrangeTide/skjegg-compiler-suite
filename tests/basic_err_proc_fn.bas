REM @ of an FN must fail: only a PROC has a procedure value (an FN returns).
FN gain(x AS INT) AS INT
  RETURN x + 1
ENDFN
DIM f AS PROC(INT)
f = @gain
END
