; The callsite form of the batch pipeline: no same-function producing loop
; exists -- the array is filled by a callee that takes it as a pointer
; argument and returns the mask the consuming loop walks. The fill-call
; matcher must compare the callee's stores against the callee's OWN formal
; argument, not the callsite's actual: the callee's body spells the array
; as its parameter, and a comparison against the caller's value can never
; match. (The first version of the matcher did exactly that; the shape the
; motivating workload actually has never fired, and this test pins the
; fixed behavior.)
;
; ON  -- a mask-walk prefetch loop appears right after the fill call,
;        walking the returned mask's set bits and prefetching each named
;        slot's pointer at the consuming offset;
; OFF -- the batch direction adds nothing.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=batchcall:7:120:100000:900:0/20000/0/80000/0
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-batch-pipeline -prefetch-include-l2 -prefetch-max-miss-density=0 -S < %s | FileCheck %s

; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-batch-pipeline=false -prefetch-include-l2 -prefetch-max-miss-density=0 -S < %s \
; RUN:   | FileCheck %s --check-prefix=OFF

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

%struct.node = type { ptr, i64 }

@arr = global [32 x ptr] zeroinitializer
@obj = global %struct.node zeroinitializer

; The fill callee: stores go through the FORMAL argument %a -- the array as
; the callee itself sees it, and the only spelling a comparison inside the
; callee's body can ever match.
define i64 @fill(ptr noundef %a, ptr noundef %v, i32 noundef %n) {
entry:
  br label %produce

produce:
  %i = phi i64 [ 0, %entry ], [ %i.next, %produce.latch ]
  %slot = getelementptr ptr, ptr %a, i64 %i
  store ptr %v, ptr %slot, align 8
  %i.next = add i64 %i, 1
  %c = icmp ult i64 %i.next, 4
  br i1 %c, label %produce.latch, label %done

produce.latch:
  br label %produce

done:
  ret i64 15
}

define i64 @batchcall() !dbg !4 {
entry:
  %m = call i64 @fill(ptr @arr, ptr @obj, i32 4)
  br label %walk

walk:
  %rem = phi i64 [ %m, %entry ], [ %cleared, %walk.latch ]
  %t = call i64 @llvm.cttz.i64(i64 %rem, i1 false)
  %q = getelementptr ptr, ptr @arr, i64 %t
  %p = load ptr, ptr %q, align 8, !dbg !8
  %f = getelementptr inbounds %struct.node, ptr %p, i64 0, i32 1
  %v = load i64, ptr %f, align 8, !dbg !8
  %dec = sub i64 %rem, 1
  %cleared = and i64 %rem, %dec
  %done = icmp eq i64 %cleared, 0
  br i1 %done, label %exit, label %walk.latch

walk.latch:
  br label %walk

exit:
  ret i64 %v
}

; The memory(none) mirrors what clang emits for every intrinsic: without it
; the textual declare carries no memory information, and the consuming
; loop's own ctz would look like a may-write against the array to
; AliasAnalysis in a bare opt run.
declare i64 @llvm.cttz.i64(i64, i1 immarg) memory(none)

; CHECK-LABEL: define i64 @batchcall
; CHECK: %[[M:.*]] = call i64 @fill
; CHECK-NEXT: br label %batch.pf.head
; CHECK: batch.pf.body:
; CHECK: %batch.pf.ctz = call i64 @llvm.cttz.i64(i64 %batch.pf.remain, i1 false)
; CHECK: %batch.pf.slot = getelementptr ptr, ptr @arr, i64 %batch.pf.ctz
; CHECK: %batch.pf.elem = load ptr, ptr %batch.pf.slot
; CHECK: %batch.pf.addr = getelementptr i8, ptr %batch.pf.elem, i64 8
; CHECK: call void @llvm.prefetch.p0(ptr %batch.pf.addr, i32 0, i32 3, i32 1)
; OFF-LABEL: define i64 @batchcall
; OFF-NOT: batch.pf

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1)
!1 = !DIFile(filename: "batchcall.c", directory: "/")
!2 = !{i32 2, !"Debug Info Version", i32 3}
!3 = !{i32 8, !"Dwarf Version", i32 5}
!4 = distinct !DISubprogram(name: "batchcall", scope: !1, file: !1, line: 1, unit: !0)
!8 = !DILocation(line: 8, column: 9, scope: !4)
