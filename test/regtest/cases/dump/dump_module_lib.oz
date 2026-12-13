; module-fixture: imported by dump/module.oz, not a standalone case
(block
  (type Pair <struct (a i64) (b i64)>)
  (type Unused <struct (z i64)>)
  (var calls = (: 0 i64))
  ;; Kept with its initializer, which calls a function nothing else calls.
  (var base = (call start))

  (fun start () -> i64
    (block (return 10)))

  (fun bool_to_one ((var value bool)) -> i64 (attrs (operator "cast"))
    (block
      (if value (block (return 1)))
      (return 0)))

  ;; Left out: the program adds no pairs, and an operator's uses are calls in the dump.
  (fun pair_add ((var x Pair) (var y Pair)) -> Pair (attrs (operator "+"))
    (block (return (: (struct ((a (+ (field x a) (field y a))) (b (+ (field x b) (field y b))))) Pair))))

  ;; Kept for the host, nothing calls it.
  (fun exported ((var p Pair)) -> i64 (attrs used)
    (block (return (call add (field p a) 1))))

  (fun pair_sum ((var p Pair)) -> i64
    (block
      (= calls (+ calls 1))
      (return (call add (field p a) (field p b)))))

  (fun add ((var a i64) (var b i64)) -> i64
    (block (return (+ a b))))

  (fun unused ((var u Unused)) -> i64
    (block (return (field u z)))))
