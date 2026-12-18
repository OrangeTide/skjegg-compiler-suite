REM Local collections that do not escape are reclaimed at routine exit; the
REM ones that escape (returned, or passed to a routine) are left alone. This
REM exercises both paths many times over; a leak would exhaust the arena.

FN sumsq(n AS INT) AS INT
  REM a scratch vector built, used, and dropped: reclaimed on RETURN
  DIM v AS VECTOR OF INT
  DIM i AS INT
  DIM s AS INT
  FOR i = 1 TO n
    APPEND v, i * i
  NEXT
  s = 0
  FOR i = 0 TO COUNT(v) - 1
    s = s + v(i)
  NEXT
  RETURN s
ENDFN

FN tally(n AS INT) AS INT
  REM a scratch map built, used, and dropped: reclaimed on RETURN
  DIM m AS MAP OF INT TO INT
  DIM i AS INT
  DIM s AS INT
  FOR i = 1 TO n
    m(i) = i + i
  NEXT
  s = 0
  FOR i = 1 TO n
    s = s + m(i)
  NEXT
  RETURN s
ENDFN

FN makevec(n AS INT) AS VECTOR OF INT
  REM this vector is RETURNed, so it escapes and is not reclaimed here
  DIM v AS VECTOR OF INT
  DIM i AS INT
  FOR i = 1 TO n
    APPEND v, i
  NEXT
  RETURN v
ENDFN

PROC addup(v AS VECTOR OF INT, k AS INT)
  REM the caller's vector is passed in by reference
  APPEND v, k
ENDPROC

DIM total AS INT
DIM k AS INT
total = 0
FOR k = 1 TO 3000
  total = total + sumsq(5)
NEXT
PRINT total

total = 0
FOR k = 1 TO 3000
  total = total + tally(4)
NEXT
PRINT total

REM an escaping vector: returned from makevec, then grown by addup
DIM w AS VECTOR OF INT
w = makevec(3)
addup(w, 99)
DIM j AS INT
total = 0
FOR j = 0 TO COUNT(w) - 1
  total = total + w(j)
NEXT
PRINT total
