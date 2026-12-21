REM FOR EACH over a MAP. The two-variable form binds the key and the value; the
REM one-variable form binds the value. Bucket order is deterministic (one shared
REM runtime), but the checks here are order-independent sums so they read the
REM same regardless. The value variable follows the vector-element rules: a plain
REM scalar writes back to the entry, and a REF <scalar> value writes through to
REM its pointee. Exact on every backend.

DIM m AS MAP OF STRING TO INT
m("a") = 1
m("bb") = 2
m("ccc") = 3
DIM total AS INT
DIM klen AS INT
DIM k AS STRING
DIM x AS INT
total = 0
klen = 0
FOR EACH k, x IN m
  total = total + x
  klen = klen + LEN(k)
NEXT
PRINT total; " "; klen

DIM s AS INT
s = 0
FOR EACH x IN m
  s = s + x
NEXT
PRINT s

DIM m2 AS MAP OF INT TO INT
m2(10) = 100
m2(20) = 200
m2(30) = 300
DIM ik AS INT
DIM iv AS INT
DIM ksum AS INT
DIM vsum AS INT
ksum = 0
vsum = 0
FOR EACH ik, iv IN m2
  ksum = ksum + ik
  vsum = vsum + iv
NEXT
PRINT ksum; " "; vsum

FOR EACH ik, iv IN m2
  iv = iv + 1
NEXT
PRINT m2(10) + m2(20) + m2(30)

DIM a AS INT
a = 5
DIM m3 AS MAP OF STRING TO REF INT
m3("x") = @a
DIM rk AS STRING
DIM rv AS INT
FOR EACH rk, rv IN m3
  PRINT rv
NEXT
FOR EACH rk, rv IN m3
  rv = rv * 2
NEXT
PRINT a

DIM me AS MAP OF INT TO INT
DIM c AS INT
c = 0
FOR EACH ik, iv IN me
  c = c + 1
NEXT
PRINT c
END
