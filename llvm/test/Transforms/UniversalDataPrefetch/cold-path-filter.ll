; The prefetch goes in at the loop header and runs on every iteration. The load
; it covers runs only on the iterations that reach its own block, so when that
; block is an arm taken once in a thousand, the body pays a thousand prefetches
; for one miss hidden. However slow the load is, that does not come out ahead.
;
; The two loops are identical but for the weights on the branch guarding the
; arm the load sits in.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=cold_arm:4:400:10000 \
; RUN:     --function=hot_arm:4:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i64 @cold_arm(ptr noundef %a, i64 noundef %n) !dbg !4 !prof !20 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %latch ]
  %r = and i64 %i, 1023
  %cond = icmp eq i64 %r, 0
  br i1 %cond, label %rare, label %latch, !prof !21

rare:
  %off = shl nsw i64 %i, 6
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !8
  %v = load i64, ptr %a.gep, align 8, !dbg !8
  br label %latch

latch:
  %val = phi i64 [ 0, %loop ], [ %v, %rare ]
  %acc.next = add i64 %acc, %val
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit, !prof !23

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @cold_arm
; CHECK-NOT: call void @llvm.prefetch

; The same loop taking the arm on all but one iteration in a thousand.
define i64 @hot_arm(ptr noundef %a, i64 noundef %n) !dbg !10 !prof !20 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %latch ]
  %r = and i64 %i, 1023
  %cond = icmp eq i64 %r, 0
  br i1 %cond, label %rare, label %latch, !prof !22

rare:
  %off = shl nsw i64 %i, 6
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !11
  %v = load i64, ptr %a.gep, align 8, !dbg !11
  br label %latch

latch:
  %val = phi i64 [ 0, %loop ], [ %v, %rare ]
  %acc.next = add i64 %acc, %val
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit, !prof !23

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @hot_arm
; CHECK: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "cold.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "cold_arm", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 5, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "hot_arm", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 34, column: 12, scope: !10)
!20 = !{!"function_entry_count", i64 1000}
!21 = !{!"branch_weights", i32 1, i32 1023}
!22 = !{!"branch_weights", i32 1023, i32 1}
!23 = !{!"branch_weights", i32 1023, i32 1}
