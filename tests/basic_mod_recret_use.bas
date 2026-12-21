REM Consume Shapes across an archive: import the record-returning FNs (Vec2's
REM layout comes along automatically), assign a result to a record variable,
REM read its fields, pass a result into a local by-reference PROC, and chain a
REM field off a call. Values are exact on every backend.
FROM Shapes IMPORT mk, scaled

PROC show(REF p AS Vec2)
  PRINT p.x; " "; p.y
ENDPROC

DIM q AS Vec2
q = mk(1, 2)
show(q)
show(scaled(3, 2, 5))
PRINT mk(3, 4).x + scaled(2, 5, 6).y
END
