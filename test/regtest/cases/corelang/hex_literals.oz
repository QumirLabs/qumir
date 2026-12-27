(block
  (fun <main> ()
    (block
      (output
        (+ 0x10 0XFF)
        " "
        (: 0xFFFFFFFF u32)
        " "
        (> (: 0xFFFFFFFFFFFFFFFF u64) (: 0x7FFFFFFFFFFFFFFF u64))
        " "
        0xFFFFFFFFFFFFFFFF
        " "
        (& 0xF0F0 0xFF)
        "\n"))))
