; zlib's shape with one widening in between: the mask is applied not to the
; chain PHI itself but to a zext of it, which is the same value in a wider
; type. `prev[cur & w_mask]` compiled with the index widened before the mask
; rather than after produces exactly this, and it is not a rarer form than the
; other -- which of the two a frontend emits is not something this pass gets
; to choose.
;
; Counting the mask's operands without asking where they came from cannot tell
; this apart from a mask applied to something else entirely: the operand that
; moves with the loop is the zext, not the PHI. That reading refuses the mask,
; and the copy falls through to the non-faulting sequence -- four extra
; instructions, on a loop whose whole margin is that it has few. Following the
; operand back to the PHI is what makes the answer depend on the program
; rather than on how many instructions happen to sit between the two.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=chainwalk:8:79:100000:200:90000/10000/0/0/0
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-chain-pipeline -prefetch-include-l2 -S < %s | FileCheck %s

; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-chain-pipeline=false -prefetch-include-l2 -S < %s \
; RUN:   | FileCheck %s --check-prefix=OFF

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @chainwalk(ptr noundef %prev, ptr noundef %maskp, i32 noundef %first) #0 !dbg !4 {
entry:
  %mask = load i64, ptr %maskp, align 8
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
  %wide = zext i32 %cur to i64
  %and = and i64 %wide, %mask, !dbg !8
  %gep = getelementptr inbounds i16, ptr %prev, i64 %and, !dbg !8
  %v = load i16, ptr %gep, align 2, !dbg !8
  %next32 = zext i16 %v to i32
  %more = icmp sgt i32 %next32, 5
  br i1 %more, label %loop, label %exit

exit:
  %r = phi i32 [ %f8, %loop ], [ %next32, %latch ]
  ret i32 %r
}

; The target has SVE, so falling through to the non-faulting grade would still
; produce working code; asserting setffr's absence is what makes this a test of
; the mask being taken rather than of the transform running at all.
; CHECK-LABEL: define i32 @chainwalk
; CHECK-NOT: llvm.aarch64.setffr
; CHECK: %[[W1:.*]] = zext i32 %cur to i64
; CHECK: %[[A1:.*]] = and i64 %[[W1]], %mask
; CHECK: %[[G1:.*]] = getelementptr inbounds i16, ptr %prev, i64 %[[A1]]
; CHECK: %[[C:.*]] = load i16, ptr %[[G1]]
; CHECK: %[[S:.*]] = zext i16 %[[C]] to i32
; CHECK: %[[W2:.*]] = zext i32 %[[S]] to i64
; CHECK: %[[A2:.*]] = and i64 %[[W2]], %mask
; CHECK: %[[G2:.*]] = getelementptr inbounds i16, ptr %prev, i64 %[[A2]]
; CHECK: call void @llvm.prefetch{{.*}}(ptr %[[G2]]

; OFF-LABEL: define i32 @chainwalk
; OFF-NOT: call void @llvm.prefetch
; OFF-NOT: chain.copy

attributes #0 = { "target-features"="+sve" }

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
