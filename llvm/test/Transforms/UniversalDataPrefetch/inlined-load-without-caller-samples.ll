; An inlined load is annotated from the function it is written in, whether or
; not the function it was inlined into has samples -- once
; -prefetch-inlined-needs-caller-samples is off.
;
; llvm-profgen writes each SPE sample to the innermost frame of the sampled
; address's inline stack and to nothing above it, so a function has samples
; only when a load written in it was sampled. Here only @probe's load was:
; @scan has no samples. The annotator used to start from the containing
; function's samples and walk the inline stack down, and stopped when there
; were none; the walk is gone, but by default an inlined load is still looked
; at only where the containing function has samples.
;
; The copy of the load inlined into @scan is unannotated by default and
; annotated with the option off. @probe's own, not-inlined load is annotated
; either way: the option is about inlined loads only.

; RUN: llvm-create-load-profile --output=%t.afdo --function=probe:0:400:10000
; RUN: opt -passes=universal-prefetch-annotate -prefetch-profile-file=%t.afdo \
; RUN:     -S < %s | FileCheck %s --check-prefixes=CHECK,GATED
; RUN: opt -passes=universal-prefetch-annotate -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-inlined-needs-caller-samples=true -S < %s \
; RUN:     | FileCheck %s --check-prefixes=CHECK,GATED
; RUN: opt -passes=universal-prefetch-annotate -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-inlined-needs-caller-samples=false -S < %s \
; RUN:     | FileCheck %s --check-prefixes=CHECK,LIFTED

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; CHECK-LABEL: define i64 @probe
; CHECK:         %v = load i64, ptr %p, align 8, !dbg !{{[0-9]+}}, !load_prof
define i64 @probe(ptr %p) !dbg !8 {
entry:
  %v = load i64, ptr %p, align 8, !dbg !12
  ret i64 %v, !dbg !12
}

; @scan at line 20 calls @probe at line 22; the inlined load is line 10 of
; @probe, which starts at line 10.
; CHECK-LABEL: define i64 @scan
; GATED:         %v = load i64, ptr %gep, align 8, !dbg !{{[0-9]+}}{{$}}
; LIFTED:        %v = load i64, ptr %gep, align 8, !dbg !{{[0-9]+}}, !load_prof
define i64 @scan(ptr %a, i64 %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !9
  %v = load i64, ptr %gep, align 8, !dbg !9
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly)
!1 = !DIFile(filename: "scan.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "scan", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{null}
!8 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!9 = !DILocation(line: 10, column: 12, scope: !8, inlinedAt: !10)
!10 = !DILocation(line: 22, column: 3, scope: !4)
!12 = !DILocation(line: 10, column: 12, scope: !8)
