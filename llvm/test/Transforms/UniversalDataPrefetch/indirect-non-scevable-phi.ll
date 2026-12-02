; A loop that walks an iterator passed by value carries it across the back edge
; in a header PHI of aggregate type. 502.gcc_r's try_crossjump_to_edge does
; this with edge_iterator, [2 x i64]. The PHI is on the delinquent load's
; address slice, so analyzeIndirectAccess keeps it as a carried PHI, and its
; PostOrder scan asked SCEV whether it was the induction variable without
; checking that SCEV can model the type -- an assertion on any assertions
; build (2026-10-26-indirect-slice-non-scevable-phi-design.md). It is not the
; induction variable; it is kept as a carried PHI like any other, and the
; prefetch is placed.

; RUN: llvm-create-load-profile --output=%t.afdo --function=walk:4:400:64769

; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-verbose-dump -disable-output < %s 2>&1 \
; RUN:   | FileCheck %s
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -S < %s 2>/dev/null | FileCheck %s --check-prefix=IR

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i64 @walk(ptr %start, ptr %next, i64 %n) #0 !dbg !4 {
entry:
  %s0 = load i64, ptr %start, align 8, !dbg !8
  %it0 = insertvalue [2 x i64] poison, i64 %s0, 0, !dbg !8
  br label %loop, !dbg !8

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %it = phi [2 x i64] [ %it0, %entry ], [ %it.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %e = extractvalue [2 x i64] %it, 0, !dbg !9
  %ep = inttoptr i64 %e to ptr, !dbg !9
  %fp = getelementptr inbounds i8, ptr %ep, i64 8, !dbg !10
  %f = load i64, ptr %fp, align 8, !dbg !10
  %acc.next = add i64 %acc, %f
  %np = getelementptr inbounds i64, ptr %next, i64 %i, !dbg !9
  %nv = load i64, ptr %np, align 8, !dbg !9
  %it.next = insertvalue [2 x i64] poison, i64 %nv, 0, !dbg !9
  %i.next = add nuw nsw i64 %i, 1, !dbg !8
  %ec = icmp ult i64 %i.next, %n, !dbg !8
  br i1 %ec, label %loop, label %exit, !dbg !8

exit:
  ret i64 %acc.next
}

; CHECK: [Prefetch] placed in walk for iter.c:5

; The clone takes the carried value, the next iterator, in place of the PHI.
; IR:      %nv.pref = load i64, ptr %np.pref
; IR-NEXT: %it.next.pref = insertvalue [2 x i64] poison, i64 %nv.pref, 0
; IR-NEXT: %e.pref = extractvalue [2 x i64] %it.next.pref, 0
; IR-NEXT: %ep.pref = inttoptr i64 %e.pref to ptr
; IR-NEXT: %fp.pref = getelementptr i8, ptr %ep.pref, i64 8
; IR-NEXT: call void @llvm.prefetch.p0(ptr %fp.pref, i32 0, i32 0, i32 1)

attributes #0 = { "target-cpu"="thunderx2t99" }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "iter.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "walk", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 2, column: 3, scope: !4)
!9 = !DILocation(line: 3, column: 3, scope: !4)
!10 = !DILocation(line: 5, column: 12, scope: !4)
