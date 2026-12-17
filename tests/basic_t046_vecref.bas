REM Generalized REF phase 2: a VECTOR OF REF <record> holds record pointers.
REM An element reads as a record handle (usable through a field, compared by
REM identity, and FREEd); assigning an element reseats the pointer. Values are
REM exact, so the output matches on every backend.

TYPE Item
  id AS INT
  qty AS INT
ENDTYPE

DIM v AS VECTOR OF REF Item
DIM p AS REF Item
DIM i AS INT
DIM total AS INT

REM append three freshly allocated items, filled through the element handle
FOR i = 1 TO 3
  p = NEW Item
  p.id = i
  p.qty = i * 10
  APPEND v, p
NEXT i

PRINT "count="; COUNT(v)

REM read elements back through a field
FOR i = 0 TO COUNT(v) - 1
  PRINT "item "; v(i).id; " qty "; v(i).qty
NEXT i

REM write through an element handle, then total the quantities
v(1).qty = 99
total = 0
FOR i = 0 TO COUNT(v) - 1
  total = total + v(i).qty
NEXT i
PRINT "total="; total

REM an element is a pointer: identity and null comparisons
IF v(0) <> v(1) THEN PRINT "distinct"
IF v(0) = v(0) THEN PRINT "identity"

REM reseat an element to another allocation, and to null
p = NEW Item
p.id = 42
v(0) = p
PRINT "reseat="; v(0).id
v(2) = 0
IF v(2) = 0 THEN PRINT "nulled"

REM free the live elements
FREE v(0)
FREE v(1)
PRINT "done"
END
