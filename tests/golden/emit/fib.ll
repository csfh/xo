; ModuleID = 'tests/golden/emit/fib.xo'
source_filename = "tests/golden/emit/fib.xo"

define i64 @xo.0() {
entry:
  %slot.0 = alloca ptr, align 8
  %main.result = alloca i64, align 8
  %call = call i64 @xo.1(i64 10)
  store i64 %call, ptr %main.result, align 4
  br label %main.exit

main.exit:                                        ; preds = %entry
  %result = load i64, ptr %main.result, align 4
  ret i64 %result
}

define i64 @xo.1(i64 %0) {
entry:
  %slot.0 = alloca i64, align 8
  store i64 %0, ptr %slot.0, align 4
  %load = load i64, ptr %slot.0, align 4
  %lt = icmp slt i64 %load, 2
  br i1 %lt, label %if.then, label %if.next

if.then:                                          ; preds = %entry
  %load1 = load i64, ptr %slot.0, align 4
  ret i64 %load1

if.next:                                          ; preds = %entry
  %load2 = load i64, ptr %slot.0, align 4
  %sub = sub i64 %load2, 1
  %call = call i64 @xo.1(i64 %sub)
  %load3 = load i64, ptr %slot.0, align 4
  %sub4 = sub i64 %load3, 2
  %call5 = call i64 @xo.1(i64 %sub4)
  %add = add i64 %call, %call5
  ret i64 %add
}
