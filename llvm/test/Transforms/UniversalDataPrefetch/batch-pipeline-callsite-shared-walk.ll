; Several delinquent loads reading through the pointers one fill call
; produced, at different offsets, are served by ONE mask-walk loop: the walk,
; the slot load and the element load are the same for all of them, and only
; the offset differs. Each distinct offset adds one GEP and one prefetch to
; that loop's body; a reader at an offset already prefetched adds nothing.
; Before this, each reader got a loop of its own, walking the same mask and
; reloading the same slots once per reader.
;
; The second RUN pins the budget: a mask walk costs twelve instructions,
; charged when it is placed rather than after the candidate loop. With a
; budget of exactly twelve the first reader's walk takes all of it, and no
; second offset may be added to it.
;
; Readers: +8 (line 8), +64 (line 9), and +64 again (line 10) through a
; second load of the same slot -- a different address value, so the profile
; dedup does not fold it into line 9, but the same offset into the same
; walk, so the walk's body must not grow for it.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=batchcall:7:120:100000:900:0/20000/0/80000/0 \
; RUN:     --function=batchcall:8:120:100000:900:0/20000/0/80000/0 \
; RUN:     --function=batchcall:9:120:100000:900:0/20000/0/80000/0
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-batch-pipeline -prefetch-include-l2 -prefetch-max-miss-density=0 -S < %s | FileCheck %s

; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-budget-per-function=12 \
; RUN:     -prefetch-batch-pipeline -prefetch-include-l2 -prefetch-max-miss-density=0 -S < %s \
; RUN:   | FileCheck %s --check-prefix=BUDGET

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

%struct.node = type { ptr, i64 }

@arr = global [32 x ptr] zeroinitializer
@obj = global %struct.node zeroinitializer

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
  %g = getelementptr inbounds i8, ptr %p, i64 64
  %w = load i64, ptr %g, align 8, !dbg !9
  %p.again = load ptr, ptr %q, align 8
  %h = getelementptr inbounds i8, ptr %p.again, i64 64
  %x = load i32, ptr %h, align 8, !dbg !10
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

; One loop after the call, its body carrying one prefetch per distinct
; offset, and nothing else between the call and the consuming loop.
; CHECK-LABEL: define i64 @batchcall
; CHECK: %[[M:.*]] = call i64 @fill
; CHECK-NEXT: br label %batch.pf.head
; CHECK: batch.pf.body:
; CHECK: %batch.pf.elem = load ptr, ptr %batch.pf.slot
; CHECK-NEXT: %[[A8:.*]] = getelementptr i8, ptr %batch.pf.elem, i64 8
; CHECK-NEXT: call void @llvm.prefetch.p0(ptr %[[A8]]
; CHECK-NEXT: %[[A64:.*]] = getelementptr i8, ptr %batch.pf.elem, i64 64
; CHECK-NEXT: call void @llvm.prefetch.p0(ptr %[[A64]]
; CHECK-NEXT: %batch.pf.dec =
; CHECK: batch.pf.tail:
; CHECK-NEXT: br label %walk
; CHECK-NOT: call void @llvm.prefetch
; CHECK-NOT: batch.pf.head
; CHECK: ret i64 %v

; BUDGET-LABEL: define i64 @batchcall
; BUDGET-COUNT-1: call void @llvm.prefetch
; BUDGET-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1)
!1 = !DIFile(filename: "batchcall.c", directory: "/")
!2 = !{i32 2, !"Debug Info Version", i32 3}
!3 = !{i32 8, !"Dwarf Version", i32 5}
!4 = distinct !DISubprogram(name: "batchcall", scope: !1, file: !1, line: 1, unit: !0)
!8 = !DILocation(line: 8, column: 9, scope: !4)
!9 = !DILocation(line: 9, column: 9, scope: !4)
!10 = !DILocation(line: 10, column: 9, scope: !4)
