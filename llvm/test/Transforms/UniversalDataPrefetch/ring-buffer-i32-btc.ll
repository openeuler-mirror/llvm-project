; The ring buffer asks SCEVExpander for the backedge-taken count as i64, and
; a loop that counts in i32 -- an unroller's %niter against a masked i32
; bound, the Perl_pp_padrange shape -- hands it an i32-typed SCEV.
; expandCodeFor refuses a width change, by assertion, and the link dies.
; The widening belongs at the SCEV level, where getTruncateOrZeroExtend does
; it for a non-negative count correctly; findIVLastValueSCEV already works
; this way. The ring must also complete: this test's RUN line is itself the
; regression, since before the fix opt aborts on the assertion.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=i32_count:5:400:10000 \
; RUN:     --function=i32_count:4:400:10000
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @i32_count(ptr noundef %a, ptr noundef %b, i32 noundef %m) !dbg !4 {
entry:
  %and = and i32 %m, 1022
  %t0 = icmp eq i32 %and, 0
  br i1 %t0, label %exit, label %ph

ph:
  br label %loop

loop:
  %i = phi i32 [ 0, %ph ], [ %i.next, %loop ]
  %igep = getelementptr i32, ptr %a, i32 %i
  %idx = load i32, ptr %igep, align 4, !dbg !8
  %ext = sext i32 %idx to i64
  %bgep = getelementptr i32, ptr %b, i64 %ext
  %v = load i32, ptr %bgep, align 4, !dbg !9
  %i.next = add nuw nsw i32 %i, 2
  %ec = icmp eq i32 %i.next, %and
  br i1 %ec, label %exit, label %loop

exit:
  ret i32 0
}

; The ring is selected (one index load, its measured latency dominating the
; ring's cost) and its codegen completes. The count the warm-up clamps
; against is widened where casts belong.
; CHECK-LABEL: define i32 @i32_count
; CHECK:       prefetch_ring
; CHECK:       call void @llvm.prefetch.p0

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "i32-btc.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "i32_count", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 6, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
