; The bound a cloned index load is clamped to has to be the end value of the
; induction variable the address slice is built on. findLoopBounds answers for
; the PHI the *latch* tests, which need not be that one: a loop can step several
; induction variables and read through one the exit condition never mentions.
;
; Taking the latch IV's bound for the slice IV's was guarded only by the two
; having the same type, which two i64 induction variables of one loop trivially
; do while running over entirely different ranges. In @two_ivs the latch counts
; %i up to %n while the slice reads a[%j], counting down from %n-1 to 0. The
; bound came out as %n + 1, a value %j never takes, so the clamp's comparison
; was false on every iteration and the cloned load read a[%n + 1] -- two
; elements past the end of the array, unconditionally, every iteration.
;
; The bound is now %j's own: its recurrence evaluated at the backedge-taken
; count, which for {n-1,+,-1} over n-1 iterations is 0. The clamp saturates to
; a[0], in bounds and a value the loop does reach.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=two_ivs:4:200:10000 --function=one_iv:4:200:10000
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-use-ring-buffer=false \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; The latch tests %i; the address slice is built on %j. No bound for %j can be
; had from the exit comparison, which says nothing about it, so the bound comes
; from %j's own recurrence instead.
define i32 @two_ivs(ptr noundef %a, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  %nm1 = add nsw i64 %n, -1
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %j = phi i64 [ %nm1, %loop.ph ], [ %j.next, %loop ]
  %sum = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %j
  %idx = load i32, ptr %a.gep, align 4, !dbg !8
  %idx.ext = sext i32 %idx to i64, !dbg !9
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !9
  %val = load i32, ptr %b.gep, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  %i.next = add nuw nsw i64 %i, 1
  %j.next = add nsw i64 %j, -1
  %ec = icmp ult i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; The cloned read of the index array is clamped to a bound that belongs to %j
; itself, and never to %n + 1, which is the latch IV's business and a value %j
; does not take. The CHECK-NOT has to stand before the first CHECK: a
; latch-derived bound would be emitted in the preheader, ahead of the loop body
; the rest of the pattern matches, and FileCheck only scans forward.
; CHECK-LABEL: define i32 @two_ivs
; CHECK-NOT:   add i64 %n, 1
; CHECK:       %iv_advanced = add i64 %j,
; CHECK:       %bound_check = icmp sge i64 %j,
; CHECK:       %safe_iv = select i1 %bound_check, i64 %iv_advanced, i64 0
; CHECK:       call void @llvm.prefetch.p0

; The same indirection read through the induction variable the latch does test.
; Nothing changes for it: the latch route still answers first, and its answer --
; where %i stops -- is still walked back a step to the last value %i takes,
; which is the %loop_bound = sub i64 %n, 1 standing in the preheader below.
define i32 @one_iv(ptr noundef %a, ptr noundef %b, i64 noundef %n) !dbg !14 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %sum = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %i
  %idx = load i32, ptr %a.gep, align 4, !dbg !18
  %idx.ext = sext i32 %idx to i64, !dbg !19
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !19
  %val = load i32, ptr %b.gep, align 4, !dbg !19
  %add = add nsw i32 %sum, %val, !dbg !19
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp ult i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; CHECK-LABEL: define i32 @one_iv
; CHECK:       %loop_bound = sub i64 %n, 1
; CHECK:       %safe_iv = select i1 %bound_check
; CHECK:       call void @llvm.prefetch.p0

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "two-ivs.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "two_ivs", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
!14 = distinct !DISubprogram(name: "one_iv", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!18 = !DILocation(line: 23, column: 12, scope: !14)
!19 = !DILocation(line: 24, column: 12, scope: !14)
