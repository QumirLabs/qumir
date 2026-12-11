; disable_exec
; A function name is not its address: (fnptr add) is.
(block
  (fun <main> ()
    (block
      (var op <fnptr i64 (i64 i64)>)
      (= op add)))

  (fun add ((var a i64) (var b i64)) -> i64
    (block
      (return (+ a b)))))
