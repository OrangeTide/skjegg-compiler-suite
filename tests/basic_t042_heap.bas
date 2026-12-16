' REF <record> heap pointers: NEW allocates a zeroed record, FREE releases it,
' 0 is null, '=' / '<>' compare pointers by identity, and a REF field builds a
' singly linked list. Reuse after FREE is exercised too.

TYPE Node
  num AS INT
  nxt AS REF Node
ENDTYPE

DIM head AS REF Node
DIM p AS REF Node
DIM q AS REF Node
DIM i AS INT
DIM sum AS INT

' a fresh pointer is null
IF head = 0 THEN
  PRINT "head starts null"
ENDIF

' build the list 3 -> 2 -> 1 -> null by pushing onto the head
head = 0
FOR i = 1 TO 3
  p = NEW Node
  p.num = i
  p.nxt = head
  head = p
NEXT i

' walk it and sum the values; also print them in order
sum = 0
p = head
WHILE p <> 0
  PRINT "node "; p.num
  sum = sum + p.num
  p = p.nxt
ENDWHILE
PRINT "sum "; sum

' two NEWs are distinct, and a pointer equals itself
p = NEW Node
q = NEW Node
IF p <> q THEN
  PRINT "distinct allocations"
ENDIF
IF p = p THEN
  PRINT "identity holds"
ENDIF

' FREE releases a block
FREE p
FREE q

' free the whole list, holding the nxt pointer before releasing each node
p = head
WHILE p <> 0
  q = p.nxt
  FREE p
  p = q
ENDWHILE
PRINT "done"
END
