; When the allowance runs out, which candidate got there first should not be
; what decides who had it. @two_loops has room for one strided prefetch and two
; loops asking for it, and the one worth covering is the one whose misses cost
; the function the most -- not the one the walk over the loops happens to reach
; first, which is the last one written.
;
; A candidate that does not fit is also not simply dropped. An indirect access
; asks for two prefetches, one for the index array and one for the data, and the
; index one sits further ahead and is the larger part of the cost. Giving it up
; leaves the data prefetch, which is where most of the benefit was, so a
; candidate too big for what is left is retried without it before being turned
; away.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=two_loops:3:400:1000000 \
; RUN:     --function=two_loops:19:400:1000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 -prefetch-budget-per-function=4 \
; RUN:     -S < %s | FileCheck %s --check-prefix=ORDER

; RUN: llvm-create-load-profile --output=%t2.afdo \
; RUN:     --function=trimmed:2:200:10000 \
; RUN:     --function=trimmed:3:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t2.afdo \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-budget-per-function=6 -S < %s | FileCheck %s --check-prefix=TRIM

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; The first loop misses a thousand times as often as the second.
define i64 @two_loops(ptr noundef %a, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  br label %loop1

loop1:
  %i1 = phi i64 [ 0, %entry ], [ %i1.next, %loop1 ]
  %acc1 = phi i64 [ 0, %entry ], [ %acc1.next, %loop1 ]
  %off1 = shl nsw i64 %i1, 6
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off1, !dbg !8
  %v1 = load i64, ptr %a.gep, align 8, !dbg !8
  %p1 = mul i64 %v1, 3
  %p2 = add i64 %p1, 7
  %p3 = mul i64 %p2, 3
  %p4 = add i64 %p3, 7
  %p5 = mul i64 %p4, 3
  %p6 = add i64 %p5, 7
  %p7 = mul i64 %p6, 3
  %p8 = add i64 %p7, 7
  %acc1.next = add i64 %acc1, %p8
  %i1.next = add nuw nsw i64 %i1, 1
  %ec1 = icmp slt i64 %i1.next, %n
  br i1 %ec1, label %loop1, label %mid

mid:
  br label %loop2

loop2:
  %i2 = phi i64 [ 0, %mid ], [ %i2.next, %loop2 ]
  %acc2 = phi i64 [ 0, %mid ], [ %acc2.next, %loop2 ]
  %off2 = shl nsw i64 %i2, 6
  %b.gep = getelementptr inbounds i64, ptr %b, i64 %off2, !dbg !9
  %v2 = load i64, ptr %b.gep, align 8, !dbg !9
  %q1 = mul i64 %v2, 3
  %q2 = add i64 %q1, 7
  %q3 = mul i64 %q2, 3
  %q4 = add i64 %q3, 7
  %q5 = mul i64 %q4, 3
  %q6 = add i64 %q5, 7
  %q7 = mul i64 %q6, 3
  %q8 = add i64 %q7, 7
  %acc2.next = add i64 %acc2, %q8
  %i2.next = add nuw nsw i64 %i2, 1
  %ec2 = icmp slt i64 %i2.next, %n
  br i1 %ec2, label %loop2, label %exit

exit:
  %sum = add i64 %acc1.next, %acc2.next
  ret i64 %sum
}

; ORDER-LABEL: define i64 @two_loops
; ORDER: loop1:
; ORDER: call void @llvm.prefetch
; ORDER: loop2:
; ORDER-NOT: call void @llvm.prefetch

; c[a[i]] with an index array that misses too. Both prefetches together are more
; than the allowance holds; the data prefetch alone fits.
define i64 @trimmed(ptr noundef %a, ptr noundef %c, i64 noundef %n) !dbg !10 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %i, !dbg !11
  %idx = load i64, ptr %a.gep, align 8, !dbg !11
  %c.gep = getelementptr inbounds i64, ptr %c, i64 %idx, !dbg !12
  %v = load i64, ptr %c.gep, align 8, !dbg !12
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; One prefetch, and it is the one for c[]: its address is the value read out of
; a[], so it is the address the load was waiting on.
; TRIM-LABEL: define i64 @trimmed
; TRIM: %c.gep.pref = getelementptr i64, ptr %c, i64 %idx.pref
; TRIM: call void @llvm.prefetch.p0(ptr %c.gep.pref,
; TRIM-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "order.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "two_loops", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 20, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "trimmed", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 42, column: 12, scope: !10)
!12 = !DILocation(line: 43, column: 12, scope: !10)
