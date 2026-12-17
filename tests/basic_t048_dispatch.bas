REM Generalized REF phase 3: dispatch tables. An array (or vector) element may
REM be a PROC/FN pointer, so DIM ops(n) AS FN(...) AS T builds a jump table and
REM ops(k)(x) calls the element indirectly. Values are exact, so the output
REM matches on every backend.

FN addone(x AS INT) AS INT
  RETURN x + 1
ENDFN

FN dbl(x AS INT) AS INT
  RETURN x * 2
ENDFN

FN square(x AS INT) AS INT
  RETURN x * x
ENDFN

REM a two-argument FN pointer stored in a table
FN combine(a AS INT, b AS INT) AS INT
  RETURN a * 10 + b
ENDFN

REM a void PROC pointer table, writing through a global sum
DIM acc AS INT

PROC addto(x AS INT)
  acc = acc + x
ENDPROC

PROC subfrom(x AS INT)
  acc = acc - x
ENDPROC

DIM ops(3) AS FN(INT) AS INT
DIM i AS INT

ops(0) = @addone
ops(1) = @dbl
ops(2) = @square

REM call each entry on the same input
FOR i = 0 TO 2
  PRINT "ops("; i; ")(5)="; ops(i)(5)
NEXT i

REM index chosen at runtime, result fed into another entry
PRINT "chain="; ops(1)(ops(0)(9))

REM a two-arg dispatch entry
DIM bin(2) AS FN(INT, INT) AS INT
bin(0) = @combine
PRINT "combine="; bin(0)(7, 3)

REM a vector of FN pointers works the same way
DIM vops AS VECTOR OF FN(INT) AS INT
APPEND vops, @square
APPEND vops, @addone
PRINT "vcount="; COUNT(vops)
PRINT "vops0="; vops(0)(6)
PRINT "vops1="; vops(1)(6)

REM a void PROC dispatch table called as a statement
DIM acts(2) AS PROC(INT)
acts(0) = @addto
acts(1) = @subfrom
acc = 100
acts(0)(30)
acts(1)(5)
PRINT "acc="; acc
END
