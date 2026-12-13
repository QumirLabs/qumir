(block
  (fun <main> () -> i64
    (block
      (var x = 1)
      (var x_1 = (: 2 u8))
      (var total = 0)
      ;; Hides x: the dump names it x_2, x_1 being taken.
      (if (> x 0)
        (block
          (var x = 5)
          (= total (+ total x))))
      (var i = 0)
      (var values <array i64 1> [0 2])
      (for i 0 2 1
        (block (= values [i] (* i 2))))
      (var ok = #t)
      (var half = 0.5)
      ;; A cast prints its type: no (: ... u64) around it.
      (var bits = (bitcast half u64))
      (var wide = (cast x_1 i64))
      (if ok
        (block (= total (+ total (cast x_1 i64) (index values 2) (cast (* half 4.0) i64)))))
      (return (+ total (call apply (fnptr twice) x)))))

  (fun twice ((var x i64)) -> i64
    (block (return (* x 2))))

  ;; The parameter has the name of a function.
  (fun apply ((var twice <fnptr i64 (i64)>) (var x i64)) -> i64
    (block (return (call twice x)))))
