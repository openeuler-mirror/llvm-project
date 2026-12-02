; The miss-density filter skips a loop that misses on too much of the little
; work it does, on the grounds that such a loop is bounded by memory throughput
; and a prefetch cannot start a transfer the hardware is not already starting.
; What saturates the memory system is lines requested, though, and two
; delinquent loads on the same line request one line between them. Counting
; them as two misses inflates the density of exactly the loops -- two fields of
; one record -- where the second load never reaches memory at all, and skips
; them for a saturation that is not there.
;
; Both loops below have two delinquent loads and the same amount of work. In
; @same_line the two are 8 bytes apart, so they are one line and one miss; in
; @apart they are a kilobyte apart and really are two. Only the second is dense
; enough to skip.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=same_line:4:400:10000 --function=same_line:5:400:10000 \
; RUN:     --function=apart:4:400:10000 --function=apart:5:400:10000
; RUN: opt -mtriple=aarch64-unknown-linux-gnu -mcpu=hip09 \
; RUN:     -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i64 @same_line(ptr noundef %a, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %gep.lo = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !8
  %v.lo = load i64, ptr %gep.lo, align 8, !dbg !8
  %off.hi = add nsw i64 %off, 1
  %gep.hi = getelementptr inbounds i64, ptr %a, i64 %off.hi, !dbg !9
  %v.hi = load i64, ptr %gep.hi, align 8, !dbg !9
  %s = add i64 %v.lo, %v.hi
  %f1 = mul i64 %s, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %acc.next = add i64 %acc, %f6
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @same_line
; CHECK: call void @llvm.prefetch

define i64 @apart(ptr noundef %a, i64 noundef %n) !dbg !10 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %gep.lo = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !11
  %v.lo = load i64, ptr %gep.lo, align 8, !dbg !11
  %off.hi = add nsw i64 %off, 128
  %gep.hi = getelementptr inbounds i64, ptr %a, i64 %off.hi, !dbg !12
  %v.hi = load i64, ptr %gep.hi, align 8, !dbg !12
  %s = add i64 %v.lo, %v.hi
  %f1 = mul i64 %s, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %acc.next = add i64 %acc, %f6
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @apart
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "density.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "same_line", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 5, column: 12, scope: !4)
!9 = !DILocation(line: 6, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "apart", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 44, column: 12, scope: !10)
!12 = !DILocation(line: 45, column: 12, scope: !10)
