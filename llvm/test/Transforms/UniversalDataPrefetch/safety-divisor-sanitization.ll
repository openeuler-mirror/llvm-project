; The address slice is cloned onto an induction variable the loop has not
; reached yet, so an instruction in it can be handed operands the original never
; saw. For a division that means a divisor of zero, which traps -- and for
; signed division the most negative dividend over -1, which traps as well. The
; loop itself never divides by either, or it would have crashed; the clone can,
; because it runs a future iteration early and because it runs on the near side
; of any store the loop would have made before getting there.
;
; A clamp fixes this without a branch. Substituting 1 for a divisor that is 0 or
; -1 makes the division non-faulting, and the address it then computes is wrong
; on exactly the iterations that would have trapped: one wasted prefetch, no
; change to what the loop computes.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=scaled:3:400:10000 --function=unsigned_scaled:3:400:10000 \
; RUN:     --function=const_divisor:3:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; b[100000 / a[i]] -- no control flow at all, so this is not about flattening a
; branch. The division is on the straight-line path the loop itself takes, and
; it still needs the guard, because the clone runs it on a[i + distance].
define i32 @scaled(ptr noundef %a, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !8
  %av = load i32, ptr %a.gep, align 4, !dbg !8
  %q = sdiv i32 100000, %av
  %q.ext = sext i32 %q to i64, !dbg !9
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %q.ext, !dbg !9
  %val = load i32, ptr %b.gep, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; Adding one folds the two trapping divisors, 0 and -1, onto 0 and 1, so one
; unsigned compare covers both. The loop's own division is left alone.
; CHECK-LABEL: define i32 @scaled
; CHECK: %[[BUMP:[0-9]+]] = add i32 %av.pref, 1
; CHECK: %div.trap = icmp ult i32 %[[BUMP]], 2
; CHECK: %div.safe = select i1 %div.trap, i32 1, i32 %av.pref
; CHECK: %q.pref = sdiv i32 100000, %div.safe
; CHECK: %b.gep.pref = getelementptr i32, ptr %b, i64 %q.ext.pref
; CHECK: call void @llvm.prefetch.p0(ptr %b.gep.pref,
; CHECK: %q = sdiv i32 100000, %av{{$}}

; Unsigned division has only the one trapping divisor, so it costs one compare
; rather than an add and a compare.
define i32 @unsigned_scaled(ptr noundef %a, ptr noundef %b,
                            i64 noundef %n) !dbg !10 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !11
  %av = load i32, ptr %a.gep, align 4, !dbg !11
  %q = udiv i32 100000, %av
  %q.ext = zext i32 %q to i64, !dbg !12
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %q.ext, !dbg !12
  %val = load i32, ptr %b.gep, align 4, !dbg !12
  %add = add nsw i32 %sum, %val, !dbg !12
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @unsigned_scaled
; CHECK: %div.trap = icmp eq i32 %av.pref, 0
; CHECK: %div.safe = select i1 %div.trap, i32 1, i32 %av.pref
; CHECK: %q.pref = udiv i32 100000, %div.safe
; CHECK: call void @llvm.prefetch.p0(

; A divisor that cannot be zero needs no guard, whatever the operands ahead of
; the loop turn out to be.
define i32 @const_divisor(ptr noundef %a, ptr noundef %b,
                          i64 noundef %n) !dbg !13 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !14
  %av = load i32, ptr %a.gep, align 4, !dbg !14
  %q = udiv i32 %av, 7
  %q.ext = zext i32 %q to i64, !dbg !15
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %q.ext, !dbg !15
  %val = load i32, ptr %b.gep, align 4, !dbg !15
  %add = add nsw i32 %sum, %val, !dbg !15
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @const_divisor
; CHECK: %q.pref = udiv i32 %av.pref, 7
; CHECK: call void @llvm.prefetch.p0(
; CHECK-NOT: div.trap

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "divisor.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "scaled", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "unsigned_scaled", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 32, column: 12, scope: !10)
!12 = !DILocation(line: 33, column: 12, scope: !10)
!13 = distinct !DISubprogram(name: "const_divisor", scope: !1, file: !1, line: 60, type: !5, scopeLine: 60, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!14 = !DILocation(line: 62, column: 12, scope: !13)
!15 = !DILocation(line: 63, column: 12, scope: !13)
