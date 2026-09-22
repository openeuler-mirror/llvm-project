; An `and` that has nothing to do with the chain index, which the chain-read
; grading must not mistake for the mask. The row selector
; `%row = and %a, %b` is computed in the loop and used in the address, but
; both its operands are loop invariant and the chain value never passes
; through it: the index built from the PHI, `%idx`, is unmasked. Nothing here
; bounds what the walk can read.
;
; The load sits behind an early exit, so the must-execute grade does not apply
; and neither does the constant-bound one -- the mask has no constant in it.
; What is left is the runtime-mask grade, and taking it here would be trusting
; a mask that says nothing about the index, which is not the trust zlib's
; `cur & s->w_mask` asks for. So the copy has to be read defensively, and on a
; target with SVE that is the non-faulting sequence.
;
; Asserting the presence of setffr is deliberate: the conservative answer is
; the expensive one, and an edit that widened the mask search would make this
; test emit a plain load instead.
;
; This shape is a guard rather than a proof: it behaves the same before and
; after the path-anchored rewrite of chainIndexIsMasked, because `%row` is not
; in the address slice under either reading. chain-slot-widened-mask.ll is the
; one that distinguishes them.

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

@table = global [4 x [65536 x i16]] zeroinitializer, align 2

define i32 @chainwalk(ptr noundef %ap, ptr noundef %bp, i32 noundef %first) #0 !dbg !4 {
entry:
  %a = load i32, ptr %ap, align 4
  %b = load i32, ptr %bp, align 4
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
  %row = and i32 %a, %b
  %row64 = zext i32 %row to i64
  %idx = zext i32 %cur to i64
  %gep = getelementptr inbounds [65536 x i16], ptr @table, i64 %row64, i64 %idx, !dbg !8
  %v = load i16, ptr %gep, align 2, !dbg !8
  %next32 = zext i16 %v to i32
  %more = icmp sgt i32 %next32, 5
  br i1 %more, label %loop, label %exit

exit:
  %r = phi i32 [ %f8, %loop ], [ %next32, %latch ]
  ret i32 %r
}

; CHECK-LABEL: define i32 @chainwalk
; CHECK: call void @llvm.aarch64.sve.setffr()
; CHECK: call <vscale x 8 x i16> @llvm.aarch64.sve.ldnf1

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
