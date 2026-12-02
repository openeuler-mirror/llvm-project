; The ring buffer has to be a power of two -- indexing it is i % size, and a
; size that is not a power of two makes that a udiv/msub pair costing about what
; the miss would have. Size and distance are the same number, so rounding the
; ring rounds the lead time, and rounding up is the direction that rounds it up
; by nearly a factor of two: a distance of 104 becomes 128, and one of 140 would
; become 256.
;
; That extra lead is only lead if the loop reaches it. Where the trip count is
; unknown nothing says it does, and the clamp the address slice needs for safety
; then holds the advanced index at the loop bound, so the iterations past the end
; re-fetch the same last element. -prefetch-ring-round-up-needs-trip-count
; rounds down instead in exactly that case.
;
; Both functions here are the same gather, b[a[i]], and the same profile: the
; index read averages 200 cycles and the data read 400, out of which the
; scheduler asks for 104 iterations of lead. They differ only in what bounds
; them -- @bounded counts to 4096, @unbounded to a value it was handed -- and so
; in whether a trip count exists at all.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=bounded:2:200:10000 --function=bounded:3:400:10000 \
; RUN:     --function=unbounded:2:200:10000 --function=unbounded:3:400:10000

; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-use-ring-buffer=true \
; RUN:     -prefetch-max-miss-density=0 -prefetch-distance-factor=1.0 \
; RUN:     -S < %s | FileCheck %s --check-prefix=OFF

; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-use-ring-buffer=true \
; RUN:     -prefetch-max-miss-density=0 -prefetch-distance-factor=1.0 \
; RUN:     -prefetch-ring-round-up-needs-trip-count=true \
; RUN:     -S < %s | FileCheck %s --check-prefix=ON

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; 4096 iterations, which SCEV reads straight off the exit condition. 128 is
; comfortably inside it, so the knob has nothing to object to and this function
; is compiled the same way either way. That is the half of the test that says
; the switch is a condition on the trip count and not a blanket round-down.
define i32 @bounded(ptr noundef %a, ptr noundef %b) !dbg !4 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !8
  %idx = load i32, ptr %a.gep, align 4, !dbg !8
  %idx.ext = sext i32 %idx to i64, !dbg !9
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !9
  %val = load i32, ptr %b.gep, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  %iv.next = add nuw nsw i64 %iv, 1
  %exitcond = icmp slt i64 %iv.next, 4096
  br i1 %exitcond, label %loop, label %exit

exit:
  ret i32 %add
}

; The mask is the ring size minus one, so it and the advance are the same
; number twice; both are checked because the two coming apart would be a
; miscompile -- the slot read would not be the slot written n iterations back.
; OFF-LABEL: define i32 @bounded
; OFF: %ring_idx = and i64 %ring_counter, 127
; OFF: %iv_advanced = add i64 %iv, 128
; ON-LABEL: define i32 @bounded
; ON: %ring_idx = and i64 %ring_counter, 127
; ON: %iv_advanced = add i64 %iv, 128

; The same gather counting to an argument. Nothing says it runs 128 times.
define i32 @unbounded(ptr noundef %a, ptr noundef %b, i64 noundef %n) !dbg !10 {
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
  %iv.next = add nuw nsw i64 %iv, 1
  %exitcond = icmp slt i64 %iv.next, %n
  br i1 %exitcond, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; 104 rounds up to 128 by default and down to 64 under the knob. Both are powers
; of two, so the ring is legal either way; what changes is only how much lead the
; loop is assumed to have.
; OFF-LABEL: define i32 @unbounded
; OFF: %ring_idx = and i64 %ring_counter, 127
; OFF: %iv_advanced = add i64 %iv, 128
; ON-LABEL: define i32 @unbounded
; ON: %ring_idx = and i64 %ring_counter, 63
; ON: %iv_advanced = add i64 %iv, 64

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "ring.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "bounded", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "unbounded", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 22, column: 12, scope: !10)
!12 = !DILocation(line: 23, column: 12, scope: !10)
