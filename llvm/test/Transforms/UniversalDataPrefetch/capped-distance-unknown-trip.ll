; A distance past -prefetch-max-iterations-ahead is cut back to it rather than
; the load being dropped, on the grounds that the cap is the furthest ahead a
; line survives to be read and so is the best distance still on offer. That
; holds while the loop is long. Where nothing bounds the trip count it does not:
; the profile asked for more lead than any distance can give, the loop may run
; twice, and the clamp the address slice needs for safety then holds it at the
; loop bound, so every iteration re-fetches the same last element. That is
; omnetpp's gate-name search.
;
; Both functions here are the same loop over a strided array. They differ only
; in what bounds them: @bounded counts to 4096, @unbounded to a value it was
; handed and so has no trip count SCEV or the profile can state. The load is
; slow the way omnetpp's is -- eleven hundred samples averaging 54 cycles, four
; in a hundred missing cache -- which leaves slowLatency() reconstructing a
; 1265 cycle slow path out of the mean, and a distance of some three hundred
; iterations out of that. Both are cut to the cap of 256.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=bounded:3:54:1160:1400:1044/70/46/0/0 \
; RUN:     --function=unbounded:3:54:1160:1400:1044/70/46/0/0

; The cap applies to both, and by default both are prefetched.
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-min-latency=15 -prefetch-preloop-count=0 \
; RUN:     -prefetch-use-ring-buffer=false \
; RUN:     -S < %s | FileCheck %s --check-prefix=OFF

; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-min-latency=15 -prefetch-preloop-count=0 \
; RUN:     -prefetch-use-ring-buffer=false \
; RUN:     -prefetch-capped-distance-needs-trip-count=true \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; 4096 iterations, which SCEV reads straight off the exit condition. The loop
; has the iterations the cap asks for, so the prefetch keeps them.
define i64 @bounded(ptr noundef %a) !dbg !4 {
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %p = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !8
  %v = load i64, ptr %p, align 8, !dbg !8
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, 4096
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; OFF-LABEL: define i64 @bounded
; OFF: call void @llvm.prefetch.p0(
; CHECK-LABEL: define i64 @bounded
; CHECK: call void @llvm.prefetch.p0(

; The same loop counting to an argument. Nothing says it reaches the cap even
; once.
define i64 @unbounded(ptr noundef %a, i64 noundef %n) !dbg !10 {
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %p = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !11
  %v = load i64, ptr %p, align 8, !dbg !11
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; OFF-LABEL: define i64 @unbounded
; OFF: call void @llvm.prefetch.p0(
; CHECK-LABEL: define i64 @unbounded
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "cap.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "bounded", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, spFlags: DISPFlagDefinition, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "unbounded", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, spFlags: DISPFlagDefinition, unit: !0)
!11 = !DILocation(line: 23, column: 12, scope: !10)
