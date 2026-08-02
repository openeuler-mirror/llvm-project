; A load profile is keyed on the source location of the load, but what the
; profiler sampled was a program counter, and the line the binary's line table
; gives for it need not be the line the IR load carries: address arithmetic and
; the load are separate machine instructions attributed to separate lines, and a
; load spelled in a loop body routinely comes out on the `for` line. Every key
; lookup then misses and the pass does nothing at all on a profile describing a
; real miss.
;
; The drift does not leave the loop, so an entry landing on any of the loop's
; lines names a miss in that loop. @drifted has one load whose address changes
; from iteration to iteration, so the entry can only mean that one. @ambiguous
; has two and the entry does not say which, so it is left alone rather than
; charged to an arbitrary one of them.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=drifted:2:400:10000 --function=ambiguous:2:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -S < %s | FileCheck %s

; Without the recovery the profile is unreachable and the pass says so.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-match-drifted-profiles=false \
; RUN:     -pass-remarks-analysis=universal-prefetch -S < %s 2>&1 \
; RUN:     | FileCheck %s --check-prefix=NODRIFT

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; The profile names line offset 2, which only the latch compare carries. The
; load is at offset 4.
define i64 @drifted(ptr noundef %a) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6, !dbg !8
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !8
  %v = load i64, ptr %a.gep, align 8, !dbg !9
  %f1 = mul i64 %v, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %acc.next = add i64 %acc, %f8
  %i.next = add nuw nsw i64 %i, 1, !dbg !8
  %ec = icmp slt i64 %i.next, 4096, !dbg !8
  br i1 %ec, label %loop, label %exit, !dbg !8

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @drifted
; CHECK: call void @llvm.prefetch

; NODRIFT: remark: {{.*}}load profile has 1 entries for this function but none of them names a load in it
; NODRIFT-LABEL: define i64 @drifted
; NODRIFT-NOT: call void @llvm.prefetch

; Two loop-varying loads, one profile entry, no way to tell which it means.
define i64 @ambiguous(ptr noundef %a, ptr noundef %b) !dbg !10 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6, !dbg !11
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !11
  %va = load i64, ptr %a.gep, align 8, !dbg !12
  %b.gep = getelementptr inbounds i64, ptr %b, i64 %off, !dbg !11
  %vb = load i64, ptr %b.gep, align 8, !dbg !12
  %v = add i64 %va, %vb
  %f1 = mul i64 %v, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %acc.next = add i64 %acc, %f8
  %i.next = add nuw nsw i64 %i, 1, !dbg !11
  %ec = icmp slt i64 %i.next, 4096, !dbg !11
  br i1 %ec, label %loop, label %exit, !dbg !11

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @ambiguous
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "drift.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "drifted", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 3, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "ambiguous", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 32, column: 3, scope: !10)
!12 = !DILocation(line: 34, column: 12, scope: !10)
