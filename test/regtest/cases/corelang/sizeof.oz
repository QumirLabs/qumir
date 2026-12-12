(block
  (use "Цвета")
  (type Padded <struct (tag i8) (value i64)>)
  (type Nested <struct (flag bool) (inner Padded) (link <ptr u8>) (hook <fnptr i64 (i64)>)>)

  (fun <main> ()
    (block
      ; цвет comes from a C++ module, the others from oz.
      (output (call builtin::sizeof (cast 0 <ptr u8>)) " "
              (call builtin::sizeof (cast 0 <ptr i16>)) " "
              (call builtin::sizeof (cast 0 <ptr i32>)) " "
              (call builtin::sizeof (cast 0 <ptr i64>)) " "
              (call builtin::sizeof (cast 0 <ptr f32>)) " "
              (call builtin::sizeof (cast 0 <ptr f64>)) " "
              (call builtin::sizeof (cast 0 <ptr bool>)) " "
              (call builtin::sizeof (cast 0 <ptr цвет>)) " "
              (call builtin::sizeof (cast 0 <ptr Padded>)) "\n")
      (output (== (call builtin::sizeof (cast 0 <ptr <ptr u8>>))
                  (call builtin::sizeof (cast 0 <ptr <fnptr void ()>>))) "\n")
      ; Each instance of a generic function folds with its own T.
      (output (call elementSize (cast 0 <ptr i16>)) " "
              (call elementSize (cast 0 <ptr Padded>)) " "
              (call builtin::sizeof (cast 0 <ptr <vec f32 4>>)) "\n")

      ; Nested is target-sized; the .ir golden holds its native size as a literal.
      ; Its bool comes first, so the element p [i] writes starts i * sizeof bytes in.
      (var size = (call builtin::sizeof (cast 0 <ptr Nested>)))
      (var count = 3)
      (var words <array i64 1> [1 (// (* count size) 8)])
      (var items = (cast (cast words <ptr i64>) <ptr Nested>))
      (= items [(- count 1)] (: (struct ((flag #t) (inner (: (struct ((tag (: 7 i8)) (value 42))) Padded))
                                          (link (cast 0 <ptr u8>)) (hook (fnptr twice)))) Nested))
      (var bytes = (cast (cast words <ptr i64>) <ptr u8>))
      (assert (== (index bytes (* (- count 1) size)) (: 1 u8)))
      (var last = (index items (- count 1)))
      (output (call (field last hook) (field (field last inner) value)) "\n")))

  (fun twice ((var x i64)) -> i64
    (block
      (return (* 2 x))))

  (fun elementSize [T] ((var p <ptr T>)) -> i64
    (block
      (return (call builtin::sizeof (cast 0 <ptr T>))))))
