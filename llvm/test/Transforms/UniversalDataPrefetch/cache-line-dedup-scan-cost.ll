; Two candidates can share a line only if the pass could ever say so: two
; loop-local loads in the same loop, or two loads a callee reaches through the
; same call, off the same base. Every other pair is a no before it is asked.
;
; Cache-line dedup used to ask every pair anyway. It compared each candidate
; with every candidate kept before it, so its cost was the square of the
; function's candidate count. Layer 3 adds one candidate per call site per
; delinquent load in the callee. Under CSSPGO, 502.gcc_r's
; internal_dfa_insn_code calls get_attr_memory and its siblings from hundreds of
; switch arms, each with many inlined copies of the same few loads, and the
; ThinLTO link spent 39 minutes in this loop instead of 50 seconds.
;
; @dispatch below is that shape in miniature. Four call sites reach @probe,
; whose two loads are 256 bytes apart on one base, so nothing is merged and
; eight candidates are kept. Each of them can only ever be compared with the
; other load at its own call site: four comparisons, not 0+1+...+7 = 28.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=probe:1:400:10000 --function=probe:2:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-verbose-dump -disable-output < %s 2>&1 | FileCheck %s

; CHECK: [Prefetch] line-dedup scan in dispatch: candidates=8 kept=8 compared=4
; CHECK-NOT: [Prefetch] dedup in dispatch

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; The record at &t[pos]: its head, and a field 256 bytes in.
define i64 @probe(ptr noundef %t, i64 noundef %pos) noinline !dbg !10 {
entry:
  %slot = getelementptr inbounds i64, ptr %t, i64 %pos, !dbg !12
  %a = load i64, ptr %slot, align 8, !dbg !12
  %bp = getelementptr inbounds i8, ptr %slot, i64 256, !dbg !13
  %b = load i64, ptr %bp, align 8, !dbg !13
  %sum = add i64 %a, %b
  ret i64 %sum
}

; No loop, so its candidates are Layer 3: one per call site per load in @probe.
define i64 @dispatch(ptr noundef %t, i64 noundef %pos, i32 noundef %k) !dbg !4 {
entry:
  switch i32 %k, label %d [
    i32 0, label %a0
    i32 1, label %a1
    i32 2, label %a2
  ]
a0:
  %r0 = call i64 @probe(ptr %t, i64 %pos), !dbg !8
  br label %out
a1:
  %r1 = call i64 @probe(ptr %t, i64 %pos), !dbg !14
  br label %out
a2:
  %r2 = call i64 @probe(ptr %t, i64 %pos), !dbg !15
  br label %out
d:
  %r3 = call i64 @probe(ptr %t, i64 %pos), !dbg !16
  br label %out
out:
  %r = phi i64 [ %r0, %a0 ], [ %r1, %a1 ], [ %r2, %a2 ], [ %r3, %d ]
  ret i64 %r
}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "attr.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "dispatch", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 2, column: 12, scope: !10)
!13 = !DILocation(line: 3, column: 12, scope: !10)
!14 = !DILocation(line: 15, column: 12, scope: !4)
!15 = !DILocation(line: 17, column: 12, scope: !4)
!16 = !DILocation(line: 19, column: 12, scope: !4)
