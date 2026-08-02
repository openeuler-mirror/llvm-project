; Loop::blocks() includes the blocks of nested sub-loops, so a delinquent load
; in an inner loop used to be collected once per enclosing loop level.
;
; The extra outer-loop candidate is not merely a redundant prefetch: its address
; is expanded against the outer loop while the access is an AddRec of the inner
; loop, which produced a module that failed the verifier with "Instruction does
; not dominate all uses".

; RUN: llvm-create-load-profile --output=%t.afdo --function=nested:2:200:10000
; The loop is deliberately tight, so the miss-density filter would reject it;
; disable that filter here to keep this test about candidate duplication alone.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

@sink = external global i32

define void @nested(ptr noundef %a, i64 noundef %n) !dbg !4 {
entry:
  br label %outer

outer:
  %i = phi i64 [ 0, %entry ], [ %i.next, %outer.latch ]
  br label %inner

inner:
  %j = phi i64 [ 0, %outer ], [ %j.next, %inner ]
  %gep = getelementptr inbounds i32, ptr %a, i64 %j, !dbg !8
  %v = load i32, ptr %gep, align 4, !dbg !8
  store i32 %v, ptr @sink, align 4
  %j.next = add nuw nsw i64 %j, 1
  %inner.cond = icmp slt i64 %j.next, %n
  br i1 %inner.cond, label %inner, label %outer.latch

outer.latch:
  %i.next = add nuw nsw i64 %i, 1
  %outer.cond = icmp slt i64 %i.next, %n
  br i1 %outer.cond, label %outer, label %exit

exit:
  ret void
}

; CHECK-LABEL: define void @nested
; CHECK-COUNT-1: call void @llvm.prefetch
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "nested.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "nested", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
