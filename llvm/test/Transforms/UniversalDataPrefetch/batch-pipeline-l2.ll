; The Layer-2 form of the batch pipeline: the consuming load sits in a
; callee, its pointer hangs directly off the callee's argument, and that
; argument is an array element the caller's fill callee produced -- the
; netdev_rule_matches_key shape. The fill-call matcher here reads the
; fill callee's FORMAL argument for its stores, exactly as the Layer-1
; callsite form does; until that fix this recognizer never fired.
;
; ON  -- the mask-walk prefetch loop appears right after the fill call,
;        prefetching each named slot's pointer at the callee's field
;        offset;
; OFF -- the batch direction adds nothing.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=consume:7:120:100000:900:0/20000/0/80000/0
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-min-latency=15 \
; RUN:     -prefetch-call-chain-honest-lead=false -prefetch-call-chain-min-insns=8 \
; RUN:     -prefetch-include-l2 -prefetch-max-miss-density=0 -prefetch-batch-pipeline -S < %s \
; RUN:     | FileCheck %s

; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-min-latency=15 \
; RUN:     -prefetch-call-chain-honest-lead=false -prefetch-call-chain-min-insns=8 \
; RUN:     -prefetch-include-l2 -prefetch-max-miss-density=0 -prefetch-batch-pipeline=false -S < %s \
; RUN:   | FileCheck %s --check-prefix=OFF

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

%struct.rule = type { i64, ptr, i64 }

@arr = global [32 x ptr] zeroinitializer
@obj = global %struct.rule zeroinitializer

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

; The consuming load hangs directly off the callee's argument: the field,
; not the pointer, is what is read; the pointer came from the caller's
; batch.
define void @consume(ptr noundef %p) !dbg !5 {
entry:
  %f = getelementptr inbounds %struct.rule, ptr %p, i64 0, i32 2
  %v = load i64, ptr %f, align 8, !dbg !9
  ret void
}

define i64 @batchl2() !dbg !4 {
entry:
  %m = call i64 @fill(ptr @arr, ptr @obj, i32 4)
  br label %walk

walk:
  %rem = phi i64 [ %m, %entry ], [ %cleared, %walk.latch ]
  %t = call i64 @llvm.cttz.i64(i64 %rem, i1 false)
  %q = getelementptr ptr, ptr @arr, i64 %t
  %p = load ptr, ptr %q, align 8
  call void @consume(ptr noundef %p), !dbg !8
  %dec = sub i64 %rem, 1
  %cleared = and i64 %rem, %dec
  %done = icmp eq i64 %cleared, 0
  br i1 %done, label %exit, label %walk.latch

walk.latch:
  br label %walk

exit:
  ret i64 0
}

; The memory(none) mirrors what clang emits for every intrinsic: without it
; the textual declare carries no memory information, and the consuming
; loop's own ctz would look like a may-write against the array to
; AliasAnalysis in a bare opt run.
declare i64 @llvm.cttz.i64(i64, i1 immarg) memory(none)

; CHECK-LABEL: define i64 @batchl2
; CHECK: %[[M:.*]] = call i64 @fill
; CHECK-NEXT: br label %batch.pf.head
; CHECK: batch.pf.body:
; CHECK: %batch.pf.ctz = call i64 @llvm.cttz.i64(i64 %batch.pf.remain, i1 false)
; CHECK: %batch.pf.slot = getelementptr ptr, ptr @arr, i64 %batch.pf.ctz
; CHECK: %batch.pf.elem = load ptr, ptr %batch.pf.slot
; CHECK: %batch.pf.addr = getelementptr i8, ptr %batch.pf.elem, i64 16
; CHECK: call void @llvm.prefetch.p0(ptr %batch.pf.addr, i32 0, i32 3, i32 1)
; OFF-LABEL: define i64 @batchl2
; OFF-NOT: batch.pf

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1)
!1 = !DIFile(filename: "batchl2.c", directory: "/")
!2 = !{i32 2, !"Debug Info Version", i32 3}
!3 = !{i32 8, !"Dwarf Version", i32 5}
!4 = distinct !DISubprogram(name: "batchl2", scope: !1, file: !1, line: 1, unit: !0)
!5 = distinct !DISubprogram(name: "consume", scope: !1, file: !1, line: 10, unit: !0)
!8 = !DILocation(line: 8, column: 9, scope: !4)
!9 = !DILocation(line: 17, column: 9, scope: !5)
