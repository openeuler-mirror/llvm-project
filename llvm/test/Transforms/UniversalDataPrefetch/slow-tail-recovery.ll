; What a prefetch is worth is the stall it removes, and the stall a load exposes
; is the part of it that waited on something a prefetch could have fetched. An
; average taken over every access mixes that part with the hits, and the mixture
; is not what the load costs: nine accesses out of ten answered by L1 and the
; tenth by memory average out to something an L1 hit and a DRAM miss both fail
; to describe, and it is the tenth that a prefetch would remove.
;
; So a load is delinquent when the accesses that wait are slow enough and common
; enough to be worth reaching, not when its mean is large. @diluted below is such
; a load: it waits on memory one time in ten, its slow accesses take 324 cycles,
; and its mean is 36. @never_slow is answered by L1 every time, and @too_rare
; waits just as long as @diluted does but does it one time in two hundred --
; recovering the tail must not turn either of those into a reason to fetch.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=diluted:3:36:10000:324:9000/0/0/1000/0 \
; RUN:     --function=never_slow:3:12:10000:20:10000/0/0/0/0 \
; RUN:     --function=too_rare:3:5:200000:400:199000/0/0/1000/0
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i64 @diluted(ptr noundef %a, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !8
  %v = load i64, ptr %a.gep, align 8, !dbg !8
  %f1 = mul i64 %v, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %acc.next = add i64 %acc, %f8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; The mean of 36 falls under the threshold a load has to clear to be worth
; fetching for, and one iteration of lead time would already cover it. What the
; prefetch is there for is the tenth of the accesses that wait 324, and both
; questions -- whether to fetch and how far ahead -- are asked of those: 38
; iterations at a 512 byte stride.
; CHECK-LABEL: define i64 @diluted
; CHECK: add i64 %{{.*}}, 19456
; CHECK: call void @llvm.prefetch

define i64 @never_slow(ptr noundef %a, i64 noundef %n) !dbg !10 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !11
  %v = load i64, ptr %a.gep, align 8, !dbg !11
  %f1 = mul i64 %v, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %acc.next = add i64 %acc, %f8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; Every access is answered where it already is. There is no tail to recover and
; nothing for a fetch to bring closer.
; CHECK-LABEL: define i64 @never_slow
; CHECK-NOT: call void @llvm.prefetch

define i64 @too_rare(ptr noundef %a, i64 noundef %n) !dbg !13 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !14
  %v = load i64, ptr %a.gep, align 8, !dbg !14
  %f1 = mul i64 %v, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %acc.next = add i64 %acc, %f8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; This load waits as long as @diluted does when it waits, and being slow enough
; is not the whole of being worth fetching for. It waits one time in two
; hundred, which comes to about a cycle of stall per access -- less than the
; access would have cost had it hit, and a prefetch is issued on every one of
; them whether or not that one was going to wait.
; CHECK-LABEL: define i64 @too_rare
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "tail.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "diluted", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "never_slow", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 33, column: 12, scope: !10)
!13 = distinct !DISubprogram(name: "too_rare", scope: !1, file: !1, line: 60, type: !5, scopeLine: 60, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!14 = !DILocation(line: 63, column: 12, scope: !13)
