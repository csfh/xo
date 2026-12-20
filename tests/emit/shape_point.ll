; ModuleID = 'tests/emit/shape_point.xo'
source_filename = "tests/emit/shape_point.xo"

%xo.shape.0 = type { i64, i64 }

define i64 @xo.0() {
entry:
  %slot.0 = alloca %xo.shape.0, align 8
  %slot.1 = alloca %xo.shape.0, align 8
  %main.result = alloca i64, align 8
  store %xo.shape.0 { i64 1, i64 2 }, ptr %slot.0, align 4
  %load = load %xo.shape.0, ptr %slot.0, align 4
  %call = call %xo.shape.0 @xo.1(%xo.shape.0 %load, i64 3, i64 4)
  store %xo.shape.0 %call, ptr %slot.1, align 4
  %load1 = load %xo.shape.0, ptr %slot.1, align 4
  %fld = extractvalue %xo.shape.0 %load1, 0
  %load2 = load %xo.shape.0, ptr %slot.1, align 4
  %fld3 = extractvalue %xo.shape.0 %load2, 1
  %add = add i64 %fld, %fld3
  store i64 %add, ptr %main.result, align 4
  br label %main.exit

main.exit:                                        ; preds = %entry
  %result = load i64, ptr %main.result, align 4
  ret i64 %result
}

define %xo.shape.0 @xo.1(%xo.shape.0 %0, i64 %1, i64 %2) {
entry:
  %slot.0 = alloca %xo.shape.0, align 8
  %slot.1 = alloca i64, align 8
  %slot.2 = alloca i64, align 8
  store %xo.shape.0 %0, ptr %slot.0, align 4
  store i64 %1, ptr %slot.1, align 4
  store i64 %2, ptr %slot.2, align 4
  %fgep = getelementptr inbounds nuw %xo.shape.0, ptr %slot.0, i32 0, i32 0
  %self = load %xo.shape.0, ptr %slot.0, align 4
  %rfld = extractvalue %xo.shape.0 %self, 0
  %load = load i64, ptr %slot.1, align 4
  %add = add i64 %rfld, %load
  store i64 %add, ptr %fgep, align 4
  %fgep1 = getelementptr inbounds nuw %xo.shape.0, ptr %slot.0, i32 0, i32 1
  %self2 = load %xo.shape.0, ptr %slot.0, align 4
  %rfld3 = extractvalue %xo.shape.0 %self2, 1
  %load4 = load i64, ptr %slot.2, align 4
  %add5 = add i64 %rfld3, %load4
  store i64 %add5, ptr %fgep1, align 4
  %self6 = load %xo.shape.0, ptr %slot.0, align 4
  ret %xo.shape.0 %self6
}
