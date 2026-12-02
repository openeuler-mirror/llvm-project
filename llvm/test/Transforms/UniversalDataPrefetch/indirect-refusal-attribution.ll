; analyzeIndirectAccess() has thirteen ways to give up, and until
; 2026-09-18-indirect-refusal-attribution-design.md every one of them was
; reported as tryIndirectPlacement()'s first line -- one bucket that held 4678
; of 502.gcc_r's 28933 candidates and said nothing about any of them. Each exit
; now records its own line under its own counter.
;
; Two functions refused by two different exits. What is pinned is that the
; refusal names the analysis that made it (`Indirect@`) rather than the caller
; that noticed it (`Distance@`); that the two line numbers differ is a property
; of `__LINE__`, not of the pass, so FileCheck is not asked to compare them.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=scan_call_writes:3:400:64769 \
; RUN:     --function=chase_no_iv:2:400:64769

; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-verbose-dump -disable-output < %s 2>&1 \
; RUN:   | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; The index passes through a call that may write memory. Cloning the slice
; would run that call a second time, ahead of the loop, and the loop can
; observe the difference -- so the slice is refused whatever its shape.
define i64 @scan_call_writes(ptr %a, ptr %b, i64 %n) #0 !dbg !4 {
entry:
  br label %loop, !dbg !8

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %ga = getelementptr inbounds i64, ptr %a, i64 %i, !dbg !8
  %x = load i64, ptr %ga, align 8, !dbg !9
  %j = call i64 @remap_and_count(i64 %x) #2, !dbg !9
  %gb = getelementptr inbounds i64, ptr %b, i64 %j, !dbg !10
  %y = load i64, ptr %gb, align 8, !dbg !10
  %acc.next = add i64 %acc, %y
  %i.next = add nuw nsw i64 %i, 1, !dbg !8
  %ec = icmp ult i64 %i.next, %n, !dbg !8
  br i1 %ec, label %loop, label %exit, !dbg !8

exit:
  ret i64 %acc.next
}

; A pointer chase: the next value of the pointer is loaded from the object the
; current one points at, so SCEV sees a loop-variant load and there is no
; recurrence to be the induction variable. This is 505.mcf_r's treeup.c:147 in
; miniature, and the spec for the run-time step recorded that no step
; representation whatsoever reaches it.
define i64 @chase_no_iv(ptr %head, ptr %stop) #0 !dbg !14 {
entry:
  br label %loop, !dbg !18

loop:
  %p = phi ptr [ %head, %entry ], [ %next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %vp = getelementptr inbounds i8, ptr %p, i64 8, !dbg !19
  %v = load i64, ptr %vp, align 8, !dbg !19
  %acc.next = add i64 %acc, %v
  %next = load ptr, ptr %p, align 8, !dbg !18
  %ec = icmp ne ptr %next, %stop, !dbg !18
  br i1 %ec, label %loop, label %exit, !dbg !18

exit:
  ret i64 %acc.next
}

declare i64 @remap_and_count(i64)

; CHECK-DAG: [Prefetch] rejected in scan_call_writes for chase.c:4 {{.*}} reason=Indirect@{{[0-9]+}}
; CHECK-DAG: [Prefetch] rejected in chase_no_iv for chase.c:13 {{.*}} reason=Indirect@{{[0-9]+}}
; CHECK-NOT: reason=Distance@
; CHECK-NOT: [Prefetch] placed

attributes #0 = { "target-cpu"="thunderx2t99" }
; nounwind and willreturn, so the only thing left for the gate to refuse is
; that it writes. Take that away and this candidate goes down a different path.
attributes #2 = { nounwind willreturn }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "chase.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "scan_call_writes", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 2, column: 3, scope: !4)
!9 = !DILocation(line: 3, column: 3, scope: !4)
!10 = !DILocation(line: 4, column: 12, scope: !4)
!14 = distinct !DISubprogram(name: "chase_no_iv", scope: !1, file: !1, line: 11, type: !5, scopeLine: 11, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!18 = !DILocation(line: 12, column: 3, scope: !14)
!19 = !DILocation(line: 13, column: 3, scope: !14)
