; disable_jsexec: test_exec.js has no runtime error goldens.
(block
  (fun <main> ()
    (block
      (var f = (cast 0 <fnptr i64 (i64)>))
      (output "before\n")
      (output (call f 1) "\n"))))
