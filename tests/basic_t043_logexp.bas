REM Natural logarithm LOG and exponential EXP, rolled in from blep8's float
REM builtins. The two exact cases (EXP(0) = 1, LOG(1) = 0) print their FLOAT
REM result directly; every other check prints a tolerance-based pass flag (an
REM INT 0 or 1), so the golden output is identical on every backend and does
REM not depend on the last digit of the software polynomials (unlike t018_trig,
REM which is why this test needs no ColdFire exclusion).

DIM e AS FLOAT

REM exact endpoints
PRINT "exp0="; EXP(0.0)
PRINT "log1="; LOG(1.0)

REM a non-positive LOG argument yields 0, as SQR does
PRINT "logneg="; LOG(-5.0)
PRINT "logzero="; LOG(0.0)

REM e = EXP(1) ~ 2.718281828
e = EXP(1.0)
PRINT "e_ok="; (ABS(e - 2.7182818284) < 0.00001)

REM ln 2 ~ 0.6931471805
PRINT "ln2_ok="; (ABS(LOG(2.0) - 0.6931471805) < 0.00001)

REM EXP(2) = e^2 ~ 7.389056099
PRINT "exp2_ok="; (ABS(EXP(2.0) - 7.3890560989) < 0.00001)

REM round trips: LOG and EXP invert each other
PRINT "logexp_ok="; (ABS(LOG(EXP(3.0)) - 3.0) < 0.00001)
PRINT "explog_ok="; (ABS(EXP(LOG(5.0)) - 5.0) < 0.00001)

REM a large and a small argument stay finite and ordered
PRINT "mono_ok="; (EXP(5.0) > EXP(4.0))
PRINT "logmono_ok="; (LOG(100.0) > LOG(10.0))
END
