; A load whose own value, fed back through the back edge, is the index of its
; next access: the hash-chain shape. The recurrence is the one matchCarriedPhi
; refuses and matchChainPhi takes, and the prefetch is not an address further
; ahead -- there is none that can be computed -- but the load itself copied to
; the top of the loop, one step early, with the prefetch it issues covering
; the copy's own next step.
;
; The loop here has one block, so the load is guaranteed to execute on every
; iteration that begins and the copy is not speculative on any path: it is an
; ordinary load rather than the non-faulting sequence, whatever the mask is.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=chainwalk:6:79:100000:200:90000/10000/0/0/0
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-chain-pipeline -prefetch-include-l2 -S < %s | FileCheck %s

; The transform is the whole reason this loop is reachable at all: without the
; option the chain PHI is refused as a recurrence and nothing is emitted.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-chain-pipeline=false -prefetch-include-l2 -S < %s \
; RUN:   | FileCheck %s --check-prefix=OFF

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

@table = global [1024 x i16] zeroinitializer, align 2

define i32 @chainwalk(ptr noundef %initp, ptr noundef %maskp, i64 noundef %n) !dbg !4 {
entry:
  %first = load i32, ptr %initp, align 4
  %mask = load i32, ptr %maskp, align 4
  br label %loop

loop:
  %cur = phi i32 [ %first, %entry ], [ %next32, %loop ]
  %and = and i32 %cur, 1023, !dbg !8
  %idx = zext i32 %and to i64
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

; The copy is an ordinary load of the masked slot the iteration is about to
; read, and the prefetch is the same projection run on what the copy read --
; the address the next iteration's copy reads.
; CHECK-LABEL: define i32 @chainwalk
; CHECK: %[[A1:.*]] = and i32 %cur, 1023
; CHECK: %[[G1:.*]] = getelementptr inbounds i16, ptr @table
; CHECK: %[[C:.*]] = load i16, ptr %[[G1]]
; CHECK: %[[S:.*]] = zext i16 %[[C]] to i32
; CHECK: %[[A2:.*]] = and i32 %[[S]], 1023
; CHECK: %[[G2:.*]] = getelementptr inbounds i16, ptr @table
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
!8 = !DILocation(line: 7, column: 12, scope: !4)
