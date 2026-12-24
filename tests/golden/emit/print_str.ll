; ModuleID = 'tests/golden/emit/print_str.xo'
source_filename = "tests/golden/emit/print_str.xo"

%xo.shape.0 = type { { ptr, i64, ptr } }

@.str.0 = private unnamed_addr constant [5 x i8] c"world"
@.str.1 = private unnamed_addr constant [5 x i8] c"hello"
@str = private unnamed_addr constant [11 x i8] c"greeting{ \00", align 1
@str.1 = private unnamed_addr constant [7 x i8] c"text: \00", align 1
@str.2 = private unnamed_addr constant [3 x i8] c" }\00", align 1

define void @xo.0() {
entry:
  %slot.0 = alloca ptr, align 8
  %slot.1 = alloca ptr, align 8
  %slot.2 = alloca ptr, align 8
  %slot.3 = alloca ptr, align 8
  %slot.4 = alloca ptr, align 8
  %slot.5 = alloca ptr, align 8
  %slot.6 = alloca ptr, align 8
  %slot.7 = alloca ptr, align 8
  %slot.8 = alloca ptr, align 8
  %slot.9 = alloca ptr, align 8
  call void @xo.1({ ptr, i64, ptr } { ptr @.str.0, i64 5, ptr null })
  call void @xo.2(%xo.shape.0 { { ptr, i64, ptr } { ptr @.str.1, i64 5, ptr null } })
  ret void
}

define void @xo.1({ ptr, i64, ptr } %0) {
entry:
  %slot.0 = alloca { ptr, i64, ptr }, align 8
  store { ptr, i64, ptr } %0, ptr %slot.0, align 8
  %load = load { ptr, i64, ptr }, ptr %slot.0, align 8
  %sptr = extractvalue { ptr, i64, ptr } %load, 0
  %slen = extractvalue { ptr, i64, ptr } %load, 1
  call void @xo_print_bytes(ptr %sptr, i64 %slen)
  ret void
}

define void @xo.2(%xo.shape.0 %0) {
entry:
  %slot.0 = alloca %xo.shape.0, align 8
  store %xo.shape.0 %0, ptr %slot.0, align 8
  %load = load %xo.shape.0, ptr %slot.0, align 8
  call void @xo_print_lock()
  call void @xo.print.0(%xo.shape.0 %load)
  call void @xo_write_nl()
  call void @xo_print_unlock()
  ret void
}

declare void @xo_print_bytes(ptr, i64)

define internal void @xo.print.0(%xo.shape.0 %0) {
entry:
  call void @xo_write_str(ptr @str)
  call void @xo_write_str(ptr @str.1)
  %pfld = extractvalue %xo.shape.0 %0, 0
  %sptr = extractvalue { ptr, i64, ptr } %pfld, 0
  %slen = extractvalue { ptr, i64, ptr } %pfld, 1
  call void @xo_write_str_quoted(ptr %sptr, i64 %slen)
  call void @xo_write_str(ptr @str.2)
  ret void
}

declare void @xo_write_str(ptr)

declare void @xo_write_str_quoted(ptr, i64)

declare void @xo_print_lock()

declare void @xo_print_unlock()

declare void @xo_write_nl()
