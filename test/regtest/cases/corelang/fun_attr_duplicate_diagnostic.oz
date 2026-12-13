; disable_exec
(block
  (fun <main> ()
    (block
      (output (call twice 2) "\n")))

  (fun twice ((var x i64)) -> i64 (attrs inline inline)
    (block (return (* x 2)))))
