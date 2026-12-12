REM An FN cannot return a PROC(...) value.
FN pick() AS PROC(INT)
  RETURN 0
ENDFN
END
