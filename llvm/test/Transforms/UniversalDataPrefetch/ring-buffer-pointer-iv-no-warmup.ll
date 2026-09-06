; A loop walked by a pointer, with an integer counter the latch tests: the
; address slice's induction variable is the pointer, the ring's counter
; cannot be (it is counted from zero and masked), and the ring's codegen
; refuses -- but only after emitting its alloca and its whole warm-up, which
; a return does not undo. The caller falls back to the clone path and the
; loop keeps a dead buffer and up to n loads and stores in its preheader.
; The ring is not selected for a pointer walk any more: canUseRingBuffer
; asks the induction variable's type, and codegen asks again, before
; anything is emitted.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=ptr_walk:5:400:10000 \
; RUN:     --function=ptr_walk:4:400:10000
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @ptr_walk(ptr noundef %a, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %ph, label %exit

ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %ph ], [ %i.next, %loop ]
  %p = phi ptr [ %a, %ph ], [ %p.next, %loop ]
  %idx = load i32, ptr %p, align 4, !dbg !8
  %ext = sext i32 %idx to i64
  %bgep = getelementptr i32, ptr %b, i64 %ext
  %v = load i32, ptr %bgep, align 4, !dbg !9
  %p.next = getelementptr i32, ptr %p, i64 1
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 0
}

; The clone path serves the candidate on its own; nothing of the ring's
; remains in the function.
; CHECK-LABEL: define i32 @ptr_walk
; CHECK-NOT:   prefetch_ring
; CHECK-NOT:   ring_init
; CHECK:       call void @llvm.prefetch.p0

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "ptr-walk.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "ptr_walk", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 6, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
