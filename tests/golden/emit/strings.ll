; ModuleID = 'tests/golden/emit/strings.xo'
source_filename = "tests/golden/emit/strings.xo"

@.str.0 = private unnamed_addr constant [2 x i8] c"hi"

define i1 @xo.0() {
entry:
  %slot.0 = alloca { ptr, i64, ptr }, align 8
  %slot.1 = alloca { ptr, i64, ptr }, align 8
  %main.result = alloca i1, align 1
  store { ptr, i64, ptr } { ptr @.str.0, i64 2, ptr null }, ptr %slot.0, align 8
  store { ptr, i64, ptr } { ptr @.str.0, i64 2, ptr null }, ptr %slot.1, align 8
  %load = load { ptr, i64, ptr }, ptr %slot.0, align 8
  %load1 = load { ptr, i64, ptr }, ptr %slot.1, align 8
  %aptr = extractvalue { ptr, i64, ptr } %load, 0
  %alen = extractvalue { ptr, i64, ptr } %load, 1
  %bptr = extractvalue { ptr, i64, ptr } %load1, 0
  %blen = extractvalue { ptr, i64, ptr } %load1, 1
  %streq = call i8 @xo_str_eq(ptr %aptr, i64 %alen, ptr %bptr, i64 %blen)
  %seq = icmp ne i8 %streq, 0
  store i1 %seq, ptr %main.result, align 1
  br label %main.exit

main.exit:                                        ; preds = %entry
  %result = load i1, ptr %main.result, align 1
  ret i1 %result
}

declare i8 @xo_str_eq(ptr, i64, ptr, i64)
