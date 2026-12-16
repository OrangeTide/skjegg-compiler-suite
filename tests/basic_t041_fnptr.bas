REM Function pointers, seeded from blep8's function-pointer feature. A variable
REM or parameter may hold a function pointer typed FN(params) AS ret. @name
REM yields the pointer (for an FN its return type is carried); calling the
REM variable calls through it and yields the result. PROC(...) procedure values
REM (void callbacks) still work as before.

FN dbl(x AS INT) AS INT
  RETURN x * 2
ENDFN

FN inc(x AS INT) AS INT
  RETURN x + 1
ENDFN

FN addf(a AS FLOAT, b AS FLOAT) AS FLOAT
  RETURN a + b
ENDFN

REM a function pointer passed as a parameter and called through
FN apply(f AS FN(INT) AS INT, v AS INT) AS INT
  RETURN f(v)
ENDFN

DIM g AS FN(INT) AS INT
DIM h AS FN(FLOAT, FLOAT) AS FLOAT

g = @dbl
PRINT "g="; g(21)
g = @inc
PRINT "g2="; g(21)
PRINT "apply_dbl="; apply(@dbl, 5)
PRINT "apply_inc="; apply(@inc, 5)

h = @addf
PRINT "h="; h(FLOAT(3), FLOAT(4))
PRINT "nested="; apply(@dbl, apply(@inc, 10))
END
