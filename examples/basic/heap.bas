REM heap: a binary min-heap used as a priority queue.
REM
REM The heap lives in a 1-based array: the children of node i are at 2*i and
REM 2*i+1, and the parent of i is at i DIV 2. The smallest key is always at the
REM root, heap(1). Push sifts a new key up toward the root; PopMin removes the
REM root, moves the last key into its place, and sifts it down. Build takes an
REM already-filled array and heapifies it bottom up, which is cheaper than
REM pushing the keys one at a time.
REM
REM The heap storage and the key count (num) are module-scope globals so the routines can
REM share them without passing the array around. The program fills the heap,
REM heapifies it, then pops every key, which prints them in ascending order.

DIM heap(64) AS INT      REM heap(1..num); slot 0 is unused
DIM num AS INT

REM Exchange two heap slots.
PROC Exchange(i AS INT, j AS INT)
  DIM t AS INT
  t = heap(i)
  heap(i) = heap(j)
  heap(j) = t
ENDPROC

REM Move the key at i up while it is smaller than its parent.
PROC SiftUp(i AS INT)
  DIM p AS INT
  WHILE i > 1
    p = i DIV 2
    IF heap(p) <= heap(i) THEN EXIT WHILE
    Exchange(p, i)
    i = p
  ENDWHILE
ENDPROC

REM Move the key at i down while a child is smaller.
PROC SiftDown(i AS INT)
  DIM c AS INT
  WHILE 1 = 1
    c = i * 2
    IF c > num THEN EXIT WHILE
    REM pick the smaller of the two children
    IF c + 1 <= num THEN
      IF heap(c + 1) < heap(c) THEN
        c = c + 1
      ENDIF
    ENDIF
    IF heap(i) <= heap(c) THEN EXIT WHILE
    Exchange(i, c)
    i = c
  ENDWHILE
ENDPROC

REM Add one key to the heap.
PROC Push(v AS INT)
  num = num + 1
  heap(num) = v
  SiftUp(num)
ENDPROC

REM Turn the unordered keys in heap(1..num) into a heap, bottom up.
PROC Build()
  DIM i AS INT
  FOR i = num DIV 2 TO 1 STEP -1
    SiftDown(i)
  NEXT
ENDPROC

REM Remove and return the smallest key. The caller must not pop an empty heap.
FN PopMin() AS INT
  DIM r AS INT
  r = heap(1)
  heap(1) = heap(num)
  num = num - 1
  SiftDown(1)
  RETURN r
ENDFN

REM ---- driver ----

DIM i AS INT
DIM keys(11) AS INT      REM keys(1..10); DIM bound N gives indices 0..N-1

REM Seed the array with an unsorted set, then heapify it in one pass.
keys(1) = 23
keys(2) = 1
keys(3) = 17
keys(4) = 42
keys(5) = 5
keys(6) = 9
keys(7) = 13
keys(8) = 2
keys(9) = 31
keys(10) = 8

num = 10
FOR i = 1 TO num
  heap(i) = keys(i)
NEXT
Build()

PRINT "root after Build: "; heap(1)

REM Push a couple more keys through the incremental path.
Push(0)
Push(20)

PRINT "drained in order:"
WHILE num > 0
  PRINT PopMin()
ENDWHILE
END
