(block
  (type Slot <struct (op <fnptr i64 (i64 i64)>) (bias i64)>)
  (type Tagged <struct (op <fnptr i64 (i64 i64)>) (tag i32)>)

  (fun <main> ()
    (block
      (var op <fnptr i64 (i64 i64)>)
      (= op (fnptr add))
      (output (call op 2 3) " " (call apply (fnptr mul) 6 7) "\n")

      (var slot <named Slot>)
      (= slot (: (struct ((op (fnptr mul)) (bias 100))) <named Slot>))
      (output (+ (call (field slot op) 4 5) (field slot bias)) "\n")

      (var table <array <fnptr i64 (i64 i64)> 1> [0 1])
      (var ops = (cast table <ptr <fnptr i64 (i64 i64)>>))
      (= ops [0] (fnptr add))
      (= ops [1] (fnptr mul))
      (output (call (index ops 0) 10 1) " " (call (index ops 1) 10 2) "\n")

      (var scale <fnptr f64 (f64 i64)>)
      (= scale (fnptr scaled))
      (output (call scale 1.5 4) "\n")
      (var say <fnptr void (i64)>)
      (= say (fnptr show))
      (call say 7)

      (var raw <ptr void>)
      (= raw (fnptr add))
      (var back = (cast (cast raw i64) <fnptr i64 (i64 i64)>))
      (output (call back 20 22) "\n")

      ; A fnptr field is pointer-sized: 8 bytes natively, 4 on wasm32.
      (var pointers <array <ptr u8> 1> [0 1])
      (= pointers [1] (cast 7 <ptr u8>))
      (var pointerWords = (cast (cast pointers <ptr <ptr u8>>) <ptr i32>))
      (var words = (if (== (index pointerWords 1) (: 7 i32)) 1 2))
      (var tagged <array Tagged 1> [0 1])
      (= tagged [1] (: (struct ((op (fnptr mul)) (tag (: 9 i32)))) Tagged))
      (var taggedWords = (cast (cast tagged <ptr Tagged>) <ptr i32>))
      (assert (== (index taggedWords (* 3 words)) (: 9 i32)))
      (output "fnptr field is pointer-sized\n")))

  (fun apply ((var f <fnptr i64 (i64 i64)>) (var a i64) (var b i64)) -> i64
    (block
      (return (call f a b))))

  (fun add ((var a i64) (var b i64)) -> i64
    (block
      (return (+ a b))))

  (fun mul ((var a i64) (var b i64)) -> i64
    (block
      (return (* a b))))

  (fun scaled ((var x f64) (var n i64)) -> f64
    (block
      (return (* x (cast n f64)))))

  (fun show ((var n i64)) -> void
    (block
      (output "show " n "\n"))))
