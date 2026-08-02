; The clone reads the index array at iv + distance, clamped to the last index
; the loop reaches. Testing the clamp on the advanced value is not enough: a
; 32-bit induction variable near its maximum plus a distance of fifty wraps to a
; large negative number, which compares as far below the bound, so the clamp
; would pass it through and the clone would read from well before the array.
;
; The test is on the induction variable instead, against the bound less the
; distance -- a subtraction of two values the loop's own exit comparison already
; holds in range, so it cannot wrap in turn, and loop-invariant, so the body is
; no more expensive for it.

; RUN: llvm-create-load-profile --output=%t.afdo --function=narrow_iv:3:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @narrow_iv(ptr noundef %a, ptr noundef %b, i32 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %iv = phi i32 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %iv.ext = sext i32 %iv to i64
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv.ext, !dbg !8
  %idx = load i32, ptr %a.gep, align 4, !dbg !8
  %idx.ext = sext i32 %idx to i64, !dbg !9
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !9
  %val = load i32, ptr %b.gep, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  %iv.next = add nsw i32 %iv, 1
  %ec = icmp slt i32 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @narrow_iv
; CHECK: %iv_advanced = add i32 %iv, [[D:[0-9]+]]
; CHECK: %iv_limit = sub i32 %loop_bound, [[D]]
; CHECK: %bound_check = icmp sle i32 %iv, %iv_limit
; CHECK: %safe_iv = select i1 %bound_check, i32 %iv_advanced, i32 %loop_bound
; CHECK-NOT: icmp slt i32 %iv_advanced

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "narrow.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "narrow_iv", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
