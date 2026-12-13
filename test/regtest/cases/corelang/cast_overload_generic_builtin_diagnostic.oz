; disable_exec
(block
  (pragma language overloads)
  (fun <main> ()
    (block
      (output (cast #t i64) "\n")))

  (fun any_to_one [T] ((var value T)) -> i64 (attrs (operator "cast"))
    (block (return 1))))
