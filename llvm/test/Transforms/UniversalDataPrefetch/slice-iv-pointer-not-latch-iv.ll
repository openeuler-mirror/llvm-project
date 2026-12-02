; A pointer induction variable that the latch does not test. The latch counts
; %i, and the address slice reads through %p, which walks the same array. The
; recurrence route answers for a pointer as for an integer -- the coefficient of
; an affine recurrence comes back unchanged where the widths agree, and the add
; that follows is SCEV pointer arithmetic -- so the bound is %p's own last
; value and the clamp is built in the pointer's domain.

; RUN: llvm-create-load-profile --output=%t.afdo --function=ptr_not_latch:3:400:10000
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-use-ring-buffer=false \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @ptr_not_latch(ptr noundef %a, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %ph, label %exit

ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %ph ], [ %i.next, %loop ]
  %p = phi ptr [ %a, %ph ], [ %p.next, %loop ]
  %sum = phi i32 [ 0, %ph ], [ %add, %loop ]
  %idx = load i32, ptr %p, align 4, !dbg !8
  %ext = sext i32 %idx to i64, !dbg !9
  %bg = getelementptr inbounds i32, ptr %b, i64 %ext, !dbg !9
  %val = load i32, ptr %bg, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  %p.next = getelementptr inbounds i32, ptr %p, i64 1
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp ult i64 %i.next, %n
  br i1 %ec, label %loop, label %le

le:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %le ]
  ret i32 %res
}

; The clamp is in the pointer's domain: a byte GEP for the advance, and an
; unsigned comparison, an address not being ordered by its sign bit. The bound
; is %p's own last value, expanded in the preheader from %p's own base %a --
; and so is what the clamp saturates to. The byte offset is pinned to 4*%n - 4,
; i.e. &a[%n - 1], the last element %p reads; an unpinned index operand would
; bind just as happily to &a[%n], one element past the end.
; CHECK-LABEL: define i32 @ptr_not_latch
; CHECK:       %[[SHL:[a-zA-Z0-9_.]+]] = shl i64 %n, 2
; CHECK:       %[[OFF:[a-zA-Z0-9_.]+]] = add i64 %[[SHL]], -4
; CHECK:       %[[END:[a-zA-Z0-9_.]+]] = getelementptr i8, ptr %a, i64 %[[OFF]]
; CHECK:       %iv_advanced = getelementptr i8, ptr %p, i64
; CHECK:       %bound_check = icmp ule ptr %p,
; CHECK:       %safe_iv = select i1 %bound_check, ptr %iv_advanced, ptr %[[END]]
; CHECK:       call void @llvm.prefetch.p0

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "ptr-not-latch.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "ptr_not_latch", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
