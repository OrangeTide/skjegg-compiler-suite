REM A dispatch-table element takes only a pointer of the element's own
REM signature. Storing an FN(FLOAT) AS FLOAT into a table of FN(INT) AS INT is
REM a compile error.
FN fadd(a AS FLOAT, b AS FLOAT) AS FLOAT
  RETURN a + b
ENDFN

DIM ops(2) AS FN(INT) AS INT
ops(0) = @fadd
END
