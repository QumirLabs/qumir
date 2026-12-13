; disable_exec
(block
  (fun <main> ()
    (block
      (output (cast #t i64) "\n")))

  (fun bool_to_one ((var value bool)) -> i64 (attrs (operator "cast"))
    (block (return 1))))
