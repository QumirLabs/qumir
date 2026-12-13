(block
  (use dump_module_lib)
  (fun <main> () -> i64
    (block
      (var p = (: (struct ((a 1) (b 2))) Pair))
      ;; The operator "cast" of the module makes this a call of bool_to_one.
      (var one = (cast (> (field p b) (field p a)) i64))
      ;; The dump prints the module's function add, so this variable is renamed.
      (var add = 3)
      (return (+ (call pair_sum p) one add (call copy_sum p) base))))

  ;; The copy is a Pair value, not a reference like its initializer.
  (fun copy_sum ((var p <ref Pair>)) -> i64
    (block
      (var copy = p)
      (return (call pair_sum copy)))))
