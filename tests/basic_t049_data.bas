REM DATA / READ / RESTORE: a program's DATA lines form one ordered pool. READ
REM takes items in order into scalars, array or vector elements, and record
REM fields; a number reads into INT/BYTE/FLOAT and a string into STRING. RESTORE
REM rewinds to the first item. The values are exact, so the output matches on
REM every backend.

TYPE Point
  x AS INT
  y AS INT
ENDTYPE

DIM a AS INT
DIM b AS INT
DIM c AS INT
READ a, b, c
PRINT "ints="; a; " "; b; " "; c

DIM who AS STRING
DIM age AS INT
READ who, age
PRINT "who="; who; " age="; age

DIM f AS FLOAT
READ f
PRINT "flt="; f

REM an INT item read into a FLOAT promotes
DIM g AS FLOAT
READ g
PRINT "promoted="; g

REM fill a fixed array in a loop after rewinding to the start
DIM t(4) AS INT
DIM i AS INT
RESTORE
FOR i = 0 TO 2
  READ t(i)
NEXT i
PRINT "tab="; t(0); " "; t(1); " "; t(2)

REM read into record fields and a vector element (rewind first)
DIM p AS Point
RESTORE
READ p.x, p.y
PRINT "point="; p.x; ","; p.y

DIM v AS VECTOR OF INT
APPEND v, 0
READ v(0)
PRINT "vec="; v(0)

DATA 10, 20, 30
DATA "Ada", 36
DATA 3.5
DATA 7
DATA -4, 5
DATA 99
END
