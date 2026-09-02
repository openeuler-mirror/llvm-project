; A loop walked by a pointer rather than by a counter -- `for (p = a; p != a + n;
; ++p) sum += b[*p];` -- is as much an indirection as the indexed form, and gets
; the same two-level prefetch.
;
; The bound it is clamped to is a pointer, and the advance is a byte GEP rather
; than an add. Loop::LoopBounds::getBounds, which the pass used to ask for the
; end value, derives nothing for a pointer induction variable -- the descriptor
; built for one carries no step instruction, a pointer being stepped by a GEP --
; so every such loop was dropped before its address had been looked at.

; RUN: llvm-create-load-profile --output=%t.afdo --function=ptr_indirect:3:200:10000
; The loop is deliberately tight, so the miss-density filter would reject it;
; disable that filter here to keep this test about the pointer walk alone.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -S < %s | FileCheck %s

; The ring buffer counts from zero and masks, neither of which a pointer does,
; so that path declines and the clone-load path takes over. Enabling it must
; therefore change nothing.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-use-ring-buffer=true -prefetch-max-miss-density=0 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @ptr_indirect(ptr noundef %a, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  %end = getelementptr inbounds i32, ptr %a, i64 %n
  br label %loop

loop:
  %p = phi ptr [ %a, %loop.ph ], [ %p.next, %loop ]
  %sum = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %idx = load i32, ptr %p, align 4, !dbg !8
  %idx.ext = sext i32 %idx to i64, !dbg !9
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !9
  %val = load i32, ptr %b.gep, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  %p.next = getelementptr inbounds i32, ptr %p, i64 1
  %exitcond = icmp ne ptr %p.next, %end
  br i1 %exitcond, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; CHECK-LABEL: define i32 @ptr_indirect

; The last pointer the loop reaches, one element back from where it stops.
; CHECK: loop.ph:
; CHECK: [[BOUND:%.*]] = getelementptr i8, ptr %end, i64 -4

; The advance and the clamp are both in the pointer's own domain: a byte GEP,
; and an unsigned comparison, addresses not being ordered by their sign bit.
; CHECK: loop:
; CHECK: [[ADV:%.*]] = getelementptr i8, ptr %p, i64
; CHECK: [[LIM:%.*]] = getelementptr i8, ptr [[BOUND]], i64
; CHECK: [[CHK:%.*]] = icmp ule ptr %p, [[LIM]]
; CHECK: [[SAFE:%.*]] = select i1 [[CHK]], ptr [[ADV]], ptr [[BOUND]]

; The index is read ahead through the clamped pointer, and the address it makes
; is what gets prefetched -- a GEP into %b, never an inttoptr of the index.
; CHECK: [[IDX:%.*]] = load i32, ptr [[SAFE]]
; CHECK: [[EXT:%.*]] = sext i32 [[IDX]] to i64
; CHECK: [[ADDR:%.*]] = getelementptr i32, ptr %b, i64 [[EXT]]
; CHECK: call void @llvm.prefetch.p0(ptr [[ADDR]],
; CHECK-NOT: inttoptr

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "ptr-indirect.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "ptr_indirect", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
