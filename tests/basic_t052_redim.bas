REM Phase 3: a collection re-DIMed each loop iteration is reclaimed between
REM iterations (its DIM frees the prior handle), so a rebuild-in-a-loop stays
REM within the arena instead of leaking. A collection DIMed in a branch is
REM freed at routine exit whether or not the branch ran.

FN vecsum(reps AS INT) AS INT
  DIM i AS INT
  DIM acc AS INT
  acc = 0
  FOR i = 1 TO reps
    DIM v AS VECTOR OF INT
    DIM j AS INT
    FOR j = 1 TO 5
      APPEND v, j * j
    NEXT
    acc = acc + v(4)
  NEXT
  RETURN acc
ENDFN

FN mapsum(reps AS INT) AS INT
  DIM i AS INT
  DIM acc AS INT
  acc = 0
  FOR i = 1 TO reps
    DIM m AS MAP OF INT TO INT
    DIM j AS INT
    FOR j = 1 TO 4
      m(j) = j * 10
    NEXT
    acc = acc + m(4)
  NEXT
  RETURN acc
ENDFN

FN cond(flag AS INT) AS INT
  DIM n AS INT
  n = 0
  IF flag <> 0 THEN
    DIM v AS VECTOR OF INT
    APPEND v, 7
    APPEND v, 8
    n = COUNT(v)
  ENDIF
  RETURN n
ENDFN

DIM a AS INT
a = vecsum(4000)
PRINT a
a = mapsum(4000)
PRINT a
PRINT cond(1)
PRINT cond(0)
