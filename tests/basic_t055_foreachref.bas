REM Generalized REF: FOR EACH over a vector of pointers. Over a VECTOR OF REF
REM <record> the loop variable binds as a record handle holding the element's
REM pointer, so node.field dereferences and writes reach the shared record. Over
REM a VECTOR OF REF <scalar> the loop variable binds by value (the dereferenced
REM pointee) and is written back through the element pointer after the body, so
REM assigning the loop variable mutates the pointee. Exact on every backend.

TYPE Item
  id AS INT
  qty AS INT
ENDTYPE

DIM v AS VECTOR OF REF Item
DIM p AS REF Item
DIM i AS INT

FOR i = 1 TO 3
  p = NEW Item
  p.id = i
  p.qty = i * 10
  APPEND v, p
NEXT i

REM FOR EACH binds a record handle; a field write reaches the shared record
FOR EACH it IN v
  it.qty = it.qty + 1
NEXT
FOR i = 0 TO COUNT(v) - 1
  PRINT v(i).id; " "; v(i).qty
NEXT i

DIM a AS INT
DIM b AS INT
DIM w AS VECTOR OF REF INT
a = 5
b = 6
APPEND w, @a
APPEND w, @b

REM read through FOR EACH: the loop variable is the dereferenced pointee
FOR EACH x IN w
  PRINT x
NEXT

REM write through FOR EACH: assigning the loop variable mutates the pointee
FOR EACH x IN w
  x = x * 2
NEXT
PRINT a
PRINT b
FOR EACH x IN w
  PRINT x
NEXT
END
