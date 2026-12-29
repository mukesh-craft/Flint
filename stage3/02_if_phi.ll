; Stage 3 de-risk template: branch with phi (see tests/test_emit.sh).
define i32 @main() {
  br i1 true, label %then, label %else
then:
  br label %join
else:
  br label %join
join:
  %r = phi i32 [ 20, %then ], [ 0, %else ]
  ret i32 %r
}
