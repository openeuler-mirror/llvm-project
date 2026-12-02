; The chain shape zlib's longest_match has, which the single-block test does
; not cover and the safety rework could silently have broken: the chain load
; sits in the latch, an early `break` leaves the loop before ever reaching it,
; and the mask is a value read from a structure rather than a constant.
;
; So the load is *not* guaranteed to execute on every iteration that begins --
; the must-execute proof does not apply -- and there is no object the mask can
; be shown to hold the index inside of. What is left is the mask on the path
; from the chain PHI to the address, which is the program's own statement of
; the table's extent, and taking it buys the copy a plain load. If this ever
; falls through to the non-faulting sequence instead, the transform stops
; paying: four extra instructions in a loop this size is what turned an
; earlier version of it into a measured 1.18% regression.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=chainwalk:8:79:100000:200:90000/10000/0/0/0
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-chain-pipeline -prefetch-include-l2 -S < %s | FileCheck %s

; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-chain-pipeline=false -prefetch-include-l2 -S < %s \
; RUN:   | FileCheck %s --check-prefix=OFF

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @chainwalk(ptr noundef %prev, ptr noundef %maskp, i32 noundef %first) !dbg !4 {
entry:
  %mask = load i32, ptr %maskp, align 4
  br label %loop

loop:
  %cur = phi i32 [ %first, %entry ], [ %next32, %latch ]
  %f1 = mul i32 %cur, 3
  %f2 = add i32 %f1, 7
  %f3 = mul i32 %f2, 3
  %f4 = add i32 %f3, 7
  %f5 = mul i32 %f4, 3
  %f6 = add i32 %f5, 7
  %f7 = mul i32 %f6, 3
  %f8 = add i32 %f7, 7
  %done = icmp sgt i32 %f8, 1000000
  br i1 %done, label %exit, label %latch

latch:
  %and = and i32 %cur, %mask, !dbg !8
  %idx = zext i32 %and to i64
  %gep = getelementptr inbounds i16, ptr %prev, i64 %idx, !dbg !8
  %v = load i16, ptr %gep, align 2, !dbg !8
  %next32 = zext i16 %v to i32
  %more = icmp sgt i32 %next32, 5
  br i1 %more, label %loop, label %exit

exit:
  %r = phi i32 [ %f8, %loop ], [ %next32, %latch ]
  ret i32 %r
}

; A plain load for the copy -- no setffr, no ldnf1 -- and the prefetch on the
; same projection applied to what the copy read.
; CHECK-LABEL: define i32 @chainwalk
; CHECK-NOT: llvm.aarch64.setffr
; CHECK: %[[A1:.*]] = and i32 %cur, %mask
; CHECK: %[[G1:.*]] = getelementptr inbounds i16, ptr %prev
; CHECK: %[[C:.*]] = load i16, ptr %[[G1]]
; CHECK: %[[S:.*]] = zext i16 %[[C]] to i32
; CHECK: %[[A2:.*]] = and i32 %[[S]], %mask
; CHECK: %[[G2:.*]] = getelementptr inbounds i16, ptr %prev
; CHECK: call void @llvm.prefetch{{.*}}(ptr %[[G2]]

; OFF-LABEL: define i32 @chainwalk
; OFF-NOT: call void @llvm.prefetch
; OFF-NOT: chain.copy

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "chainwalk.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "chainwalk", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 9, column: 12, scope: !4)
