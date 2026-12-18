REM Regression: a routine with enough 64-bit INT spills to reach the frame
REM boundary must not corrupt a caller's live value held across the call. The
REM ColdFire i64 spill slot once overlapped the saved d2-d7 block, clobbering
REM saved d7, so "<expr> + f(...)" and a loop accumulator came out wrong.

FN sumto(n AS INT) AS INT
  DIM i AS INT
  DIM s AS INT
  s = 0
  FOR i = 1 TO n
    s = s + i
  NEXT
  RETURN s
ENDFN

PRINT 10 + sumto(5)
PRINT 1000 + sumto(10)
DIM a AS INT
a = 7
PRINT a + sumto(4)
PRINT sumto(3) + sumto(6)

DIM t AS INT
DIM k AS INT
t = 0
FOR k = 1 TO 4
  t = t + sumto(k)
NEXT
PRINT t
