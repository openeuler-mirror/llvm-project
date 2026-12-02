; The ring buffer is the one transform here that changes what the loop reads:
; the ahead-load's value is stored in the ring and handed back n iterations
; later as the index the loop uses. So the clamp that keeps that load in bounds
; has to engage on exactly the iterations whose slot is never read back. A bound
; one step short of the last induction value engages one iteration early, and
; the final iteration then reads the clamped element instead of its own.
;
; The bound used to be backed out of the latch's comparison operand, which is
; the last induction value in a loop counting down (the latch tests the variable)
; but one step past it in a loop counting up (the latch tests the increment).
; The correction applied assumed the counting-up shape, so counting down came out
; one too far and silently changed the program's result.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=rev:2:12:100000 \
; RUN:     --function=rev:3:200:100000:250:4
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-iterations-ahead=8 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; The trip count is concrete so that the last induction value folds to the
; constant the clamp has to name.
define void @rev(ptr noalias noundef %a, ptr noalias noundef %b,
                 ptr noalias noundef %r) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 4096, %entry ], [ %i.next, %loop ]
  %i.next = add nsw i64 %i, -1
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %i.next, !dbg !8
  %idx = load i32, ptr %a.gep, align 4, !dbg !8
  %idxz = sext i32 %idx to i64
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idxz, !dbg !9
  %v = load i32, ptr %b.gep, align 4, !dbg !9
  %f1 = mul i32 %v, 3
  %f2 = add i32 %f1, 7
  %f3 = mul i32 %f2, 3
  %f4 = add i32 %f3, 7
  %f5 = mul i32 %f4, 3
  %f6 = add i32 %f5, 7
  %f7 = mul i32 %f6, 3
  %f8 = add i32 %f7, 7
  %r.gep = getelementptr inbounds i32, ptr %r, i64 %i.next
  store i32 %f8, ptr %r.gep, align 4
  %ec = icmp sgt i64 %i, 1
  br i1 %ec, label %loop, label %exit

exit:
  ret void
}

; The loop runs with %i from 4096 down to 1, so 1 is where it stops and the
; clamp has to let %i - 8 through for every %i that leaves it at or above 1.
; The bound used to come out as 2 and the clamp as `%i >= 10`, which robbed the
; last iteration of its own index.
; CHECK-LABEL: define void @rev
; CHECK: %[[ADV:.*]] = add i64 %{{.*}}, -8
; CHECK-NEXT: %[[CHK:.*]] = icmp sge i64 %{{.*}}, 9
; CHECK-NEXT: %{{.*}} = select i1 %[[CHK]], i64 %[[ADV]], i64 1

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "rev.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "rev", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
