REM @ of an FN whose return is not a scalar has no function-pointer form.
FN build() AS VECTOR OF INT
  DIM v AS VECTOR OF INT
  RETURN v
ENDFN
DIM f AS FN() AS INT
f = @build
END
