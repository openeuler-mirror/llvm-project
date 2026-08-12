; What is cloned out of a callee is the slice that computes the delinquent
; load's address, so the size that decides whether cloning is worth it is that
; slice's. A callee is as large as everything it does with what it reads, which
; is unrelated: the ten adds below are no part of the address and are not
; cloned. Judging the candidate by the callee's size turned away exactly the
; shape this exists for -- a two-instruction address inside a function too big
; to inline.

; RUN: llvm-create-load-profile --output=%t.afdo --function=get:1:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=10 \
; RUN:     -S < %s | FileCheck %s
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=1 \
; RUN:     -S < %s | FileCheck %s --check-prefix=TIGHT

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; Fourteen instructions, of which the address is two.
define i32 @get(ptr noundef %b, i64 noundef %idx) noinline !dbg !10 {
entry:
  %off = shl nsw i64 %idx, 6, !dbg !12
  %gep = getelementptr inbounds i32, ptr %b, i64 %off, !dbg !12
  %v = load i32, ptr %gep, align 4, !dbg !12
  %a1 = add i32 %v, 1
  %a2 = add i32 %a1, 1
  %a3 = add i32 %a2, 1
  %a4 = add i32 %a3, 1
  %a5 = add i32 %a4, 1
  %a6 = add i32 %a5, 1
  %a7 = add i32 %a6, 1
  %a8 = add i32 %a7, 1
  %a9 = add i32 %a8, 1
  %a10 = add i32 %a9, 1
  ret i32 %a10
}

define i32 @sum(ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %v = call i32 @get(ptr %b, i64 %i), !dbg !8
  %add = add nsw i32 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; CHECK-LABEL: define i32 @sum
; CHECK: %[[OFF:.*]] = shl i64 %safe_iv, 6
; CHECK: %[[GEP:.*]] = getelementptr i32, ptr %b, i64 %[[OFF]]
; CHECK: call void @llvm.prefetch.p0(ptr %[[GEP]]

; A threshold the slice itself does not fit in still turns the candidate away.
; TIGHT-LABEL: define i32 @sum
; TIGHT-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "callee.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "sum", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "get", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 2, column: 12, scope: !10)
