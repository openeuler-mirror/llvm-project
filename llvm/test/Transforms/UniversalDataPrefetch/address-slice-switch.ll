; A PHI in the address slice is rebuilt as a select, because the slice is cloned
; into one block and a PHI there has nowhere to put its incoming edges. Two arms
; need one select and the branch condition is already the i1 it takes.
;
; A switch merges more arms than that, and nothing about the rewrite is limited
; to two: the chain tests the switch's operand against each case value in turn
; and falls through to the arm reached when none of them matched. What it costs
; is a compare and a select per arm rather than one select, which is the slice's
; own business to weigh.
;
; The one shape it cannot take is a successor reached on more than one case
; value: deciding it needs those values or-ed together rather than compared one
; at a time, which is more code than an arm is worth.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=switched:11:400:10000 \
; RUN:     --function=shared_case:11:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; Three cases and a default, each reached on one value of the index read.
define i32 @switched(ptr noundef %k, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %iv = phi i64 [ 0, %loop.ph ], [ %iv.next, %latch ]
  %sum = phi i32 [ 0, %loop.ph ], [ %add, %latch ]
  %k.gep = getelementptr inbounds i32, ptr %k, i64 %iv, !dbg !8
  %kv = load i32, ptr %k.gep, align 4, !dbg !8
  switch i32 %kv, label %other [
    i32 0, label %arm0
    i32 1, label %arm1
    i32 2, label %arm2
  ]

arm0:
  %a0 = mul i32 %kv, 7
  br label %join

arm1:
  %a1 = mul i32 %kv, 11
  br label %join

arm2:
  %a2 = mul i32 %kv, 13
  br label %join

other:
  %ad = mul i32 %kv, 17
  br label %join

join:
  %idx = phi i32 [ %a0, %arm0 ], [ %a1, %arm1 ], [ %a2, %arm2 ],
                 [ %ad, %other ]
  %idx.ext = sext i32 %idx to i64, !dbg !9
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !9
  %val = load i32, ptr %b.gep, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  br label %latch

latch:
  %iv.next = add nuw nsw i64 %iv, 1
  %exitcond = icmp slt i64 %iv.next, %n
  br i1 %exitcond, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; Every arm is rebuilt on the index read ahead of the loop, and the chain tests
; the cases from the last back to the first so that the first is the one whose
; select produces the value the address is taken from. The default arm is the
; chain's tail and is tested against nothing.
; CHECK-LABEL: define i32 @switched
; CHECK: %kv.pref = load i32, ptr %k.gep.pref, align 4
; CHECK-DAG: %a0.pref = mul i32 %kv.pref, 7
; CHECK-DAG: %a1.pref = mul i32 %kv.pref, 11
; CHECK-DAG: %a2.pref = mul i32 %kv.pref, 13
; CHECK-DAG: %ad.pref = mul i32 %kv.pref, 17
; CHECK: %[[C2:.*]] = icmp eq i32 %kv.pref, 2
; CHECK: %[[S2:.*]] = select i1 %[[C2]], i32 %a2.pref, i32 %ad.pref
; CHECK: %[[C1:.*]] = icmp eq i32 %kv.pref, 1
; CHECK: %[[S1:.*]] = select i1 %[[C1]], i32 %a1.pref, i32 %[[S2]]
; CHECK: %[[C0:.*]] = icmp eq i32 %kv.pref, 0
; CHECK: %idx.pref = select i1 %[[C0]], i32 %a0.pref, i32 %[[S1]]
; CHECK: %idx.ext.pref = sext i32 %idx.pref to i64
; CHECK: %b.gep.pref = getelementptr i32, ptr %b, i64 %idx.ext.pref
; CHECK: call void @llvm.prefetch.p0(ptr %b.gep.pref,

; The same loop with cases 1 and 2 landing on one arm.
define i32 @shared_case(ptr noundef %k, ptr noundef %b, i64 noundef %n) !dbg !10 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %iv = phi i64 [ 0, %loop.ph ], [ %iv.next, %latch ]
  %sum = phi i32 [ 0, %loop.ph ], [ %add, %latch ]
  %k.gep = getelementptr inbounds i32, ptr %k, i64 %iv, !dbg !11
  %kv = load i32, ptr %k.gep, align 4, !dbg !11
  switch i32 %kv, label %other [
    i32 0, label %arm0
    i32 1, label %arm1
    i32 2, label %arm1
  ]

arm0:
  %a0 = mul i32 %kv, 7
  br label %join

arm1:
  %a1 = mul i32 %kv, 11
  br label %join

other:
  %ad = mul i32 %kv, 17
  br label %join

join:
  %idx = phi i32 [ %a0, %arm0 ], [ %a1, %arm1 ], [ %ad, %other ]
  %idx.ext = sext i32 %idx to i64, !dbg !12
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !12
  %val = load i32, ptr %b.gep, align 4, !dbg !12
  %add = add nsw i32 %sum, %val, !dbg !12
  br label %latch

latch:
  %iv.next = add nuw nsw i64 %iv, 1
  %exitcond = icmp slt i64 %iv.next, %n
  br i1 %exitcond, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; CHECK-LABEL: define i32 @shared_case
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "switch.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "switched", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 12, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "shared_case", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 43, column: 12, scope: !10)
!12 = !DILocation(line: 51, column: 12, scope: !10)
