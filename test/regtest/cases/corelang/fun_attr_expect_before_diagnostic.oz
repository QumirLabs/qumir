; disable_exec
(block
  (fun <main> ()
    (block
      (output (call twice 2) "\n")))

  (fun twice ((var x i64)) -> i64 (attrs (expect_before (> x 0)))
    (block (return (* x 2)))))
