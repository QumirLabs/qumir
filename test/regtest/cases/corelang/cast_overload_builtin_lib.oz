; module-fixture: imported by cast_overload_builtin_use_diagnostic.oz, not a standalone case
(block
  (fun bool_to_one ((var value bool)) -> i64 (attrs (operator "cast"))
    (block (return 1))))
