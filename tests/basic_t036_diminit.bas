REM DIM initializers (INT and BYTE), seeded from blep8's initializer feature.
REM A scalar takes '= value'; an array takes a braced row-major list. Values
REM fold at compile time. A module-scope DIM bakes a data image; a local DIM
REM stores after its zero-fill. Fewer values than the array holds leaves the
REM rest zero; a BYTE keeps the low 8 bits.

DIM level AS INT = 1
DIM area AS INT = 32 * 24
DIM sq(6) AS INT = {0, 1, 4, 9, 16, 25}
DIM board(3, 3) AS BYTE = {1, 0, 0, 0, 1, 0, 0, 0, 1}
DIM part(5) AS INT = {7, 8}
DIM wrap(2) AS BYTE = {250, 300}

PROC show()
  DIM loc AS INT = 42
  DIM arr(3) AS BYTE = {5, 300, 9}
  PRINT "loc="; loc
  PRINT "arr="; arr(0); " "; arr(1); " "; arr(2)
ENDPROC

PRINT "level="; level
PRINT "area="; area
PRINT "sq="; sq(0); " "; sq(3); " "; sq(5)
PRINT "board="; board(0, 0); " "; board(1, 1); " "; board(2, 2); " "; board(0, 1)
PRINT "part="; part(0); " "; part(1); " "; part(2)
PRINT "wrap="; wrap(0); " "; wrap(1)
show()
END
