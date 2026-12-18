(block
  ; Values of an empty struct as a local, arguments, results, fields and
  ; array and pointer elements. TPDE gives them no value assignment (#360).
  (type Empty <struct>)
  (type Pair <struct (a Empty) (b Empty)>)
  (type Keyed <struct (lo i64) (key Empty) (hi i64)>)

  (fun <main> ()
    (block
      (var key = (: (struct ()) Empty))
      (output (call hash key 1) "\n")
      (var made = (call make 2))
      (output (call hash made 3) " " (call hash (call relay 4) 5) "\n")
      (var two = (: (struct ((a key) (b (call make 6)))) Pair))
      (output (call both two 7) "\n")
      (var k = (call wrap (field two b) 8))
      (output (field k lo) " " (field k hi) " " (call hash (field k key) 9) " " (call sum k) "\n")
      (var arr <array Empty 1> [0 3])
      (= arr [1] key)
      (output (call hash (index arr 2) 10) "\n")
      (var p = (cast arr <ptr Empty>))
      (= p [1] (call make 11))
      (output (call hash (index p 0) 12) "\n")
      (var h <fnptr i64 (Empty i64)>)
      (= h (fnptr hash))
      (output (call h (call make 13) 14) "\n")))

  (fun hash ((var key Empty) (var salt i64)) -> i64
    (block
      (return (+ 40 salt))))

  (fun make ((var n i64)) -> Empty
    (block
      (return (: (struct ()) Empty))))

  (fun relay ((var n i64)) -> Empty
    (block
      (return (call make n))))

  (fun both ((var p Pair) (var salt i64)) -> i64
    (block
      (return (+ (call hash (field p a) salt) (call hash (field p b) salt)))))

  (fun wrap ((var key Empty) (var n i64)) -> Keyed
    (block
      (return (: (struct ((lo n) (key key) (hi (* 2 n)))) Keyed))))

  (fun sum ((var k Keyed)) -> i64
    (block
      (return (+ (field k lo) (field k hi))))))
