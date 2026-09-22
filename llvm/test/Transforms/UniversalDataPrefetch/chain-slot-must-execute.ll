; What the must-execute grade buys that no mask can: a chain walk with no mask
; at all. The index is whatever the previous slot held, so there is no `and` to
; read as a statement of the table's extent and no constant bound to prove one
; -- every mask-shaped argument for the copy's safety is unavailable here.
;
; The loop has one block, so the load is guaranteed to execute on every
; iteration that begins, and the copy therefore reads, on every iteration, the
; bytes the loop's own load is about to read. That is a proof rather than a
; trust, and it is enough on its own: the copy is an ordinary load, not the
; non-faulting sequence and not a refusal.
;
; Graded only by the mask, as the first draft of this transform was, this shape
; has nowhere to go -- it would pay four extra instructions for an FFR sequence
; on a target that has SVE and be turned away on one that does not.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=chainwalk:6:79:100000:200:90000/10000/0/0/0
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

; Every i16 the walk can produce indexes this table, so the walk is in bounds
; without anything having to mask it.
@table = global [65536 x i16] zeroinitializer, align 2

define i32 @chainwalk(ptr noundef %initp, i64 noundef %n) #0 !dbg !4 {
entry:
  %first = load i32, ptr %initp, align 4
  br label %loop

loop:
  %cur = phi i32 [ %first, %entry ], [ %next32, %loop ]
  %idx = zext i32 %cur to i64
  %gep = getelementptr inbounds i16, ptr @table, i64 %idx, !dbg !8
  %v = load i16, ptr %gep, align 2, !dbg !8
  %next32 = zext i16 %v to i32
  %f1 = mul i32 %next32, 3
  %f2 = add i32 %f1, 7
  %f3 = mul i32 %f2, 3
  %f4 = add i32 %f3, 7
  %f5 = mul i32 %f4, 3
  %f6 = add i32 %f5, 7
  %f7 = mul i32 %f6, 3
  %f8 = add i32 %f7, 7
  %more = icmp sgt i32 %f8, 5
  br i1 %more, label %loop, label %exit

exit:
  ret i32 %f8
}

; The target has SVE, so a fall-through to the non-faulting grade would be
; silent -- it would emit a working ldnf1 sequence rather than fail. Asserting
; the absence of setffr is what distinguishes "proved safe" from "read
; defensively".
; CHECK-LABEL: define i32 @chainwalk
; CHECK-NOT: llvm.aarch64.setffr
; CHECK: %[[G1:.*]] = getelementptr inbounds i16, ptr @table
; CHECK: %[[C:.*]] = load i16, ptr %[[G1]]
; CHECK: %[[S:.*]] = zext i16 %[[C]] to i32
; CHECK: %[[G2:.*]] = getelementptr inbounds i16, ptr @table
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
!8 = !DILocation(line: 7, column: 12, scope: !4)
