(block
  ;; Without --export, all four of these are global in the object.
  (fun helper ((var x i64)) -> i64
    (block (return (* x 3))))

  (fun kept ((var x i64)) -> i64 (attrs used)
    (block (return (+ x 1))))

  (fun twice [T] ((var x T)) -> T
    (block (return (+ x x))))

  (fun entry ((var x i64)) -> i64
    (block (return (+ (call helper x) (call twice (call kept x)))))))
