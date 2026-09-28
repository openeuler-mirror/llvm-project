; A search loop over the levels of a table: each level's entry is found by an
; index read from %a, and the search leaves as soon as it finds %key. Its level
; test has been tail-merged into the two arms that feed the latch, so the latch
; branch is unconditional -- no latch comparison for the loop's own bound to be
; read off -- and the exit taken on a match is decided by loaded data, so there
; is no backedge-taken count either. A cloned index load with neither bound was
; refused, as slice-iv-no-backedge-count.ll still is.
;
; The level tests still say where %i stops. Every predecessor of the latch
; leaves the loop on `%i == 15` and goes around otherwise, so the backedge runs
; only while %i is short of 15 and 15 is the last value %i takes: that is the
; bound the advanced %i is clamped to, with no step walked back.
;
; @two_limits tests a different constant on each arm, so there is no one place
; %i stops, and it is refused as before.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=level_search:4:400:10000 \
; RUN:     --function=two_limits:4:400:10000
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-use-ring-buffer=false \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; CHECK-LABEL: define i32 @level_search
; CHECK:       %bound_check = icmp sle i64 %i,
; CHECK:       %safe_iv = select i1 %bound_check, i64 %iv_advanced, i64 15
; CHECK:       getelementptr i32, ptr %a, i64 %safe_iv
; CHECK:       call void @llvm.prefetch
define i32 @level_search(ptr noundef %a, ptr noundef %b, i32 noundef %key) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %i
  %idx = load i32, ptr %a.gep, align 4, !dbg !8
  %ext = sext i32 %idx to i64, !dbg !9
  %bg = getelementptr inbounds i32, ptr %b, i64 %ext, !dbg !9
  %val = load i32, ptr %bg, align 4, !dbg !9
  %found = icmp eq i32 %val, %key
  br i1 %found, label %exit, label %next

next:
  %odd = and i32 %val, 1
  %is.odd = icmp ne i32 %odd, 0
  br i1 %is.odd, label %arm.odd, label %arm.even

arm.odd:
  %last.odd = icmp eq i64 %i, 15
  br i1 %last.odd, label %exit, label %latch

arm.even:
  %last.even = icmp eq i64 %i, 15
  br i1 %last.even, label %exit, label %latch

latch:
  %i.next = add nuw nsw i64 %i, 1
  br label %loop

exit:
  %r = phi i32 [ %val, %loop ], [ -1, %arm.odd ], [ -2, %arm.even ]
  ret i32 %r
}

; CHECK-LABEL: define i32 @two_limits
; CHECK-NOT:   call void @llvm.prefetch
; CHECK-NOT:   safe_iv
; CHECK:       ret i32
define i32 @two_limits(ptr noundef %a, ptr noundef %b, i32 noundef %key) !dbg !14 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %i
  %idx = load i32, ptr %a.gep, align 4, !dbg !15
  %ext = sext i32 %idx to i64, !dbg !16
  %bg = getelementptr inbounds i32, ptr %b, i64 %ext, !dbg !16
  %val = load i32, ptr %bg, align 4, !dbg !16
  %found = icmp eq i32 %val, %key
  br i1 %found, label %exit, label %next

next:
  %odd = and i32 %val, 1
  %is.odd = icmp ne i32 %odd, 0
  br i1 %is.odd, label %arm.odd, label %arm.even

arm.odd:
  %last.odd = icmp eq i64 %i, 15
  br i1 %last.odd, label %exit, label %latch

arm.even:
  %last.even = icmp eq i64 %i, 31
  br i1 %last.even, label %exit, label %latch

latch:
  %i.next = add nuw nsw i64 %i, 1
  br label %loop

exit:
  %r = phi i32 [ %val, %loop ], [ -1, %arm.odd ], [ -2, %arm.even ]
  ret i32 %r
}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "level-search.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "level_search", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
!14 = distinct !DISubprogram(name: "two_limits", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!15 = !DILocation(line: 4, column: 12, scope: !14)
!16 = !DILocation(line: 5, column: 12, scope: !14)
