; A function is allowed only so much added code before the prefetches stop
; paying for themselves, and what that limit is protecting is the loop body.
; Counting prefetches does not measure it: the prefetch for a strided walk is
; an address and a call, while the prefetch for b[a[i]] has to carry the whole
; address computation ahead of itself -- the ahead-load of a[], the arithmetic
; on its value, and the address that arithmetic feeds. One of those is worth
; several of the other, and a budget that counts them as one apiece lets a
; function take on far more code than it was meant to.
;
; So the budget is spent in instructions. Eight of them are two strided
; prefetches. They are not a strided prefetch and an indirect one, and it is
; the indirect one that is turned away for not fitting in what the other left.
;
; Nothing is charged for code left in the preheader: it runs once however long
; the loop is, which is not what the loop body is being protected from.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=two_strided:3:400:10000 \
; RUN:     --function=two_strided:19:400:10000 \
; RUN:     --function=indirect_first:3:200:10000 \
; RUN:     --function=indirect_first:13:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-budget-per-function=8 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; Two strided walks. Each prefetch is four instructions, so both fit.
define i64 @two_strided(ptr noundef %a, ptr noundef %b, i64 noundef %n) !dbg !4 {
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

; CHECK-LABEL: define i64 @two_strided
; CHECK: loop1:
; CHECK: call void @llvm.prefetch
; CHECK: loop2:
; CHECK: call void @llvm.prefetch

; The same strided loop, alongside one walking c[a[i]]. The strided prefetch
; takes its four instructions; the indirect one would need the ahead-load of
; a[], the clamp keeping it in bounds and the address it feeds, which is more
; than the four left, so it is not issued.
define i64 @indirect_first(ptr noundef %a, ptr noundef %b, ptr noundef %c,
                           i64 noundef %n) !dbg !10 {
entry:
  br label %loop1

loop1:
  %i1 = phi i64 [ 0, %entry ], [ %i1.next, %loop1 ]
  %acc1 = phi i64 [ 0, %entry ], [ %acc1.next, %loop1 ]
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %i1, !dbg !11
  %idx = load i64, ptr %a.gep, align 8, !dbg !11
  %c.gep = getelementptr inbounds i64, ptr %c, i64 %idx, !dbg !12
  %v1 = load i64, ptr %c.gep, align 8, !dbg !12
  %acc1.next = add i64 %acc1, %v1
  %i1.next = add nuw nsw i64 %i1, 1
  %ec1 = icmp slt i64 %i1.next, %n
  br i1 %ec1, label %loop1, label %mid

mid:
  br label %loop2

loop2:
  %i2 = phi i64 [ 0, %mid ], [ %i2.next, %loop2 ]
  %acc2 = phi i64 [ 0, %mid ], [ %acc2.next, %loop2 ]
  %off2 = shl nsw i64 %i2, 6
  %b.gep = getelementptr inbounds i64, ptr %b, i64 %off2, !dbg !13
  %v2 = load i64, ptr %b.gep, align 8, !dbg !13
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

; CHECK-LABEL: define i64 @indirect_first
; CHECK: loop1:
; CHECK-NOT: call void @llvm.prefetch
; CHECK: loop2:
; CHECK: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "budget.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "two_strided", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 20, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "indirect_first", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 42, column: 12, scope: !10)
!12 = !DILocation(line: 43, column: 12, scope: !10)
!13 = !DILocation(line: 53, column: 12, scope: !10)
