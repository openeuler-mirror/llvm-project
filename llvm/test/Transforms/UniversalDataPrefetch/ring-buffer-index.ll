; The ring buffer is indexed once per iteration. Two things have to hold for that
; index to be cheap:
;
;  - the ring size must be a power of two, so the wrap is an AND and not a urem.
;    Size and prefetch distance are the same number here -- slot i%n is read and
;    then rewritten in the same iteration, so the value it yields was stored
;    exactly n iterations earlier -- which is why the distance itself is rounded.
;  - the iteration number must come from its own counter. Deriving it from the IV
;    means dividing by the IV step, and neither division folds away when the step
;    is not a constant power of two.
;
; A udiv/urem pair costs around 20 cycles on Neoverse, i.e. most of what the
; prefetch buys back, so both have to stay out of the loop body.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=ring:3:300:10000 --function=ring:2:300:10000
; The loop is deliberately tight, so the miss-density filter would reject it;
; this test is about the index computation alone.
; RUN: opt -passes=universal-data-prefetch -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-use-ring-buffer=true -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -prefetch-max-iterations-ahead=256 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; The IV steps by 3, so recovering the iteration number from it would need a real
; division.
define i32 @ring(ptr noundef %a, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %iv = phi i64 [ 0, %loop.ph ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !8
  %idx = load i32, ptr %a.gep, align 4, !dbg !8
  %idx.ext = sext i32 %idx to i64, !dbg !9
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !9
  %val = load i32, ptr %b.gep, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  %iv.next = add nuw nsw i64 %iv, 3
  %exitcond = icmp slt i64 %iv.next, %n
  br i1 %exitcond, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; CHECK-LABEL: define i32 @ring
; The ring is a power of two, so the alloca size and the mask agree on n-1.
; CHECK: %prefetch_ring = alloca [32 x i32]
; CHECK: %ring_counter = phi i64 [ 0, %loop.ph ], [ %ring_counter_next, %loop ]
; The wrap is the only arithmetic between the counter and the slot address. The
; previous version divided the IV offset by the step here and then took a urem.
; CHECK-NOT: udiv
; CHECK-NOT: urem
; CHECK: %ring_idx = and i64 %ring_counter, 31
; CHECK: %ring_read = getelementptr [32 x i32], ptr %prefetch_ring
; CHECK: call void @llvm.prefetch
; CHECK: %ring_counter_next = add i64 %ring_counter, 1

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "ring.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "ring", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
