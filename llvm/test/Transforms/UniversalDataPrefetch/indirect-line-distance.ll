; A cloned-slice prefetch is scheduled in iterations from end to end -- the
; latency converts to iterations, the cap is in iterations, the trip-count fit
; is in iterations, and the ring rounds iterations to a power of two -- and the
; result was never converted back to bytes and compared against a cache line.
; In 523.xalancbmk_r eleven such placements prefetched 8, 16 and 56 bytes ahead
; on a 64-byte line: seven times in eight, the line the loop was already
; standing on. See the spec, 2026-09-16-indirect-line-distance-design.md.
;
; The shape is "base read out of memory inside the loop, offset by the
; induction variable". SCEV cannot make that an AddRec -- the base is an
; Instruction in the loop, so it is not loop-invariant -- so it leaves the
; affine path, and the affine path is where the only cache-line gate lives.
;
; Two element widths over one profile, so what is pinned is the byte
; arithmetic and not "the indirect path refuses more now". Both loops are
; placed at distance 18: 18 x 8 = 144 bytes clears a line, 18 x 1 = 18 bytes
; does not.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=scan_wide:3:54:64769 --function=scan_narrow:3:54:64769

; Today's behaviour, and what the knob must leave untouched when it is off.
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-indirect-line-gate=false \
; RUN:     -prefetch-verbose-dump -disable-output < %s 2>&1 \
; RUN:   | FileCheck %s --check-prefix=OFF

; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-indirect-line-gate=true \
; RUN:     -prefetch-verbose-dump -disable-output < %s 2>&1 \
; RUN:   | FileCheck %s --check-prefix=ON

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; 18 iterations x 8 bytes = 144 bytes. Two lines away; the gate must let it be.
define i64 @scan_wide(ptr %vecfield, i64 %key, i64 %n) #0 !dbg !4 {
entry:
  br label %loop, !dbg !8

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %hits = phi i64 [ 0, %entry ], [ %hits.next, %loop ]
  %base = load ptr, ptr %vecfield, align 8, !dbg !9
  %gep = getelementptr inbounds i64, ptr %base, i64 %i, !dbg !9
  %v = load i64, ptr %gep, align 8, !dbg !10
  %eq = icmp eq i64 %v, %key, !dbg !10
  %inc = zext i1 %eq to i64
  %hits.next = add i64 %hits, %inc
  %i.next = add nuw nsw i64 %i, 1, !dbg !9
  %ec = icmp slt i64 %i.next, %n, !dbg !9
  br i1 %ec, label %loop, label %exit, !dbg !9

exit:
  ret i64 %hits.next
}

; The same loop over bytes: 18 iterations x 1 byte = 18 bytes, inside the line
; this iteration is reading. Nothing else about it differs.
define i64 @scan_narrow(ptr %vecfield, i64 %key, i64 %n) #0 !dbg !14 {
entry:
  br label %loop, !dbg !18

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %hits = phi i64 [ 0, %entry ], [ %hits.next, %loop ]
  %base = load ptr, ptr %vecfield, align 8, !dbg !19
  %gep = getelementptr inbounds i8, ptr %base, i64 %i, !dbg !19
  %v8 = load i8, ptr %gep, align 1, !dbg !20
  %v = zext i8 %v8 to i64, !dbg !20
  %eq = icmp eq i64 %v, %key, !dbg !20
  %inc = zext i1 %eq to i64
  %hits.next = add i64 %hits, %inc
  %i.next = add nuw nsw i64 %i, 1, !dbg !19
  %ec = icmp slt i64 %i.next, %n, !dbg !19
  br i1 %ec, label %loop, label %exit, !dbg !19

exit:
  ret i64 %hits.next
}

; OFF-DAG: [Prefetch] placed in scan_wide for scan.c:4 {{.*}} datadist=18
; OFF-DAG: [Prefetch] placed in scan_narrow for scan.c:14 {{.*}} datadist=18
; OFF-NOT: reason=ByteDistance

; The line number is matched loosely: it is the useful half of the field, but
; pinning it would break this test on any edit above the refusal.
; ON-DAG: [Prefetch] placed in scan_wide for scan.c:4 {{.*}} datadist=18
; ON-DAG: [Prefetch] rejected in scan_narrow for scan.c:14 {{.*}} reason=ByteDistance@{{[0-9]+}}
; ON-NOT: [Prefetch] placed in scan_narrow

; A CPU, because generic AArch64 reports no cache line size at all and the
; gate does not fire on a figure the target does not have. thunderx2t99 is an
; upstream core that sets 64; the subject this came from is built with
; -mcpu=native, which on that host resolves to hip12, also 64.
attributes #0 = { "target-cpu"="thunderx2t99" }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "scan.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "scan_wide", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 2, column: 3, scope: !4)
!9 = !DILocation(line: 3, column: 3, scope: !4)
!10 = !DILocation(line: 4, column: 12, scope: !4)
!14 = distinct !DISubprogram(name: "scan_narrow", scope: !1, file: !1, line: 11, type: !5, scopeLine: 11, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!18 = !DILocation(line: 12, column: 3, scope: !14)
!19 = !DILocation(line: 13, column: 3, scope: !14)
!20 = !DILocation(line: 14, column: 12, scope: !14)
