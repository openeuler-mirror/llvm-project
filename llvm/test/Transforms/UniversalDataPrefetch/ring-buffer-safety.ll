; Ring buffer safety checks.
;
; @warmup: the preheader pre-loads n elements of a[] before the loop runs. That
; is speculative, so each read has to be clamped to the last valid iteration --
; unclamped it walks off the end of a[] whenever the trip count is below n,
; which is a real fault, not a mispredicted prefetch.
;
; @clobber: the ring buffer is the only transform here that changes semantics
; (the demand load is replaced by a value read n iterations earlier), so any
; writer to a[] must reject it. A memcpy is a writer even though it is not a
; StoreInst.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=warmup:3:300:10000 --function=warmup:2:300:10000 \
; RUN:     --function=clobber:3:300:10000 --function=clobber:2:300:10000
; The loops are deliberately tight, so the miss-density filter would reject them;
; disable that filter here to keep this test about ring-buffer safety alone.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-use-ring-buffer=true -prefetch-max-miss-density=0 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)

define i32 @warmup(ptr noundef %a, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %iv = phi i64 [ 0, %loop.ph ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !8
  %idx = load i32, ptr %a.gep, align 4, !dbg !8
  %idx.ext = sext i32 %idx to i64, !dbg !9
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !9
  %val = load i32, ptr %b.gep, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  %iv.next = add nuw nsw i64 %iv, 1
  %exitcond = icmp slt i64 %iv.next, %n
  br i1 %exitcond, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; Every speculative warm-up read is clamped to the backedge-taken count.
; CHECK-LABEL: define i32 @warmup
; CHECK: call i64 @llvm.umin.i64
; CHECK: call void @llvm.prefetch

define i32 @clobber(ptr noundef %a, ptr noundef %b, ptr noundef %src, i64 noundef %n) !dbg !10 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %iv = phi i64 [ 0, %loop.ph ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !11
  %idx = load i32, ptr %a.gep, align 4, !dbg !11
  %idx.ext = sext i32 %idx to i64, !dbg !12
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !12
  %val = load i32, ptr %b.gep, align 4, !dbg !12
  %add = add nsw i32 %sum, %val, !dbg !12
  call void @llvm.memcpy.p0.p0.i64(ptr %a, ptr %src, i64 16, i1 false)
  %iv.next = add nuw nsw i64 %iv, 1
  %exitcond = icmp slt i64 %iv.next, %n
  br i1 %exitcond, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; The memcpy may write a[], so the index load must not be served from a ring
; buffer -- no alloca, and the original load must survive.
; CHECK-LABEL: define i32 @clobber
; CHECK-NOT: alloca
; CHECK: load i32, ptr %a.gep

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "ring.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "warmup", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "clobber", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 22, column: 12, scope: !10)
!12 = !DILocation(line: 23, column: 12, scope: !10)
