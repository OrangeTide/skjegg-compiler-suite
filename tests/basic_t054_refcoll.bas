REM Generalized REF: a VECTOR OF REF <scalar> and a MAP OF K TO REF <scalar>.
REM An element (or map value) is a pointer to a scalar: reading it dereferences
REM to the pointee, APPEND / assigning a REF value (NEW, @global, another REF, or
REM 0) reseats it, and assigning a scalar writes through to the pointee, exactly
REM as a REF <scalar> variable does. Values are exact on every backend.

DIM a AS INT
DIM b AS INT
DIM v AS VECTOR OF REF INT
DIM m AS MAP OF STRING TO REF INT
DIM p AS REF INT

a = 100
b = 200
APPEND v, @a
APPEND v, @b
APPEND v, NEW INT
PRINT v(0)
PRINT v(1)
v(0) = 7
PRINT a
v(2) = 42
PRINT v(2)
p = v(1)
p = 9
PRINT b
IF v(1) = p THEN
  PRINT 1
ELSE
  PRINT 0
ENDIF

m("x") = @a
PRINT m("x")
m("x") = 55
PRINT a
m("y") = NEW INT
m("y") = 8
PRINT m("y")
