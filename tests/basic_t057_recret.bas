REM Record return-by-value from an FN or a method. The callee fills a hidden
REM caller-allocated destination (the sret pointer) and the call yields that
REM record, so it assigns to a record variable, chains through a field, and
REM passes as a record argument. Exact on every backend.

TYPE Point
  x AS INT
  y AS INT
ENDTYPE

FN make(ax AS INT, ay AS INT) AS Point
  DIM p AS Point
  p.x = ax
  p.y = ay
  RETURN p
ENDFN

FN (self AS Point) plus(REF o AS Point) AS Point
  DIM r AS Point
  r.x = self.x + o.x
  r.y = self.y + o.y
  RETURN r
ENDFN

PROC show(REF p AS Point)
  PRINT p.x; " "; p.y
ENDPROC

DIM q AS Point
q = make(11, 22)
PRINT q.x; " "; q.y

REM chain a field off a call result, and use it in arithmetic
PRINT make(3, 4).x; " "; make(3, 4).y
PRINT make(5, 6).x + make(7, 8).y

REM pass a call result straight into a record parameter (by reference)
show(make(9, 10))

REM a method that returns a record, then chain and assign
DIM a AS Point
DIM b AS Point
a = make(1, 2)
b = make(30, 40)
PRINT a.plus(b).x; " "; a.plus(b).y
DIM s AS Point
s = a.plus(b)
show(s)
END
