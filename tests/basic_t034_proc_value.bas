REM Procedure values: @name yields the procedure value of a PROC. A PROC(...)
REM variable holds one and is called indirectly, and a PROC(...) parameter
REM carries a callback a routine calls back. Both the INT-parameter and the
REM no-parameter signatures are exercised, and a variable is reassigned to a
REM different PROC of the same signature.
DIM acc AS INT

PROC addk(k AS INT)
    acc = acc + k
ENDPROC

PROC subk(k AS INT)
    acc = acc - k
ENDPROC

REM apply calls back the procedure value it is handed
PROC apply(op AS PROC(INT), k AS INT)
    op(k)
ENDPROC

DIM f AS PROC(INT)
f = @addk
f(10)                   REM acc = 10
apply(@addk, 5)         REM acc = 15
apply(@subk, 3)         REM acc = 12
f = @subk
f(2)                    REM acc = 10
PRINT acc

DIM ticks AS INT
PROC tick()
    ticks = ticks + 1
ENDPROC

DIM t AS PROC()
t = @tick
t()
t()
t()
PRINT ticks
END
