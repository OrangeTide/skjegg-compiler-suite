REM Generalized REF: a REF <scalar> record field. It auto-dereferences to its
REM pointee on a read, reseats on a REF right side (NEW, @global, another REF,
REM or 0), and writes through to the pointee on a scalar right side, exactly as
REM a REF <scalar> variable does. All values are exact on every backend.

TYPE cell
  p AS REF INT
  q AS REF FLOAT
ENDTYPE

DIM g AS INT
DIM gf AS FLOAT
DIM c AS cell
DIM n AS REF INT
DIM m AS REF INT

g = 10
c.p = @g
PRINT c.p
c.p = 25
PRINT g
PRINT c.p

n = NEW INT
c.p = n
c.p = 7
PRINT n
IF c.p = n THEN
  PRINT 1
ELSE
  PRINT 0
ENDIF

m = c.p
m = 8
PRINT n

c.p = 0
IF c.p = 0 THEN
  PRINT 1
ELSE
  PRINT 0
ENDIF

gf = 1.5
c.q = @gf
c.q = c.q + 1.0
PRINT gf
PRINT c.q

FREE n
