; ModuleID = 'tests/golden/emit/negative.xo'
source_filename = "tests/golden/emit/negative.xo"

define i64 @xo.0() {
entry:
  %main.result = alloca i64, align 8
  store i64 -9223372036854775808, ptr %main.result, align 4
  br label %main.exit

main.exit:                                        ; preds = %entry
  %result = load i64, ptr %main.result, align 4
  ret i64 %result
}
