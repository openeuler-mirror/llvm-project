; A line-zero debug location says the instruction corresponds to no source
; line. It is what is left when a location is dropped or when two are merged,
; and it is not a key. Every load-profile key is `line - subprogram line`, so
; line zero wraps to one huge offset per function which every such instruction
; shares -- and it does so on both sides of the profile. The profiler buckets
; all of a function's unattributed program counters into that one offset, and
; then the annotator hands that one bucket to every load that lost its
; location. The samples in it are real, but its count is a sum over unrelated
; loads and its latency and level mix is an average over them, so it describes
; none of them.
;
; @line_zero has the load itself at line zero, so the key is reached directly.
; @drifted_to_line_zero has the load at a real line and its address arithmetic
; at line zero, which is what puts the bogus offset among the loop's offsets
; and so makes the bucket eligible for drift matching -- where it wins, because
; drift matching takes the largest count and a bucket holding everything the
; line table could not place very often is the largest.

; The offsets are the wrapped ones: 65535 = (0 - 1) & 0xffff for a subprogram
; at line 1, and 65506 = (0 - 30) & 0xffff for one at line 30.
; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=line_zero:65535:400:10000 \
; RUN:     --function=drifted_to_line_zero:65506:400:10000

; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -S < %s | FileCheck %s

; The bucket is reachable, and acting on it is what the knob restores: with it
; both loads are prefetched, which is what says this test is not passing
; because the profile failed to name anything.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-allow-line-zero-profile=true \
; RUN:     -S < %s | FileCheck %s --check-prefix=ALLOW

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i64 @line_zero(ptr noundef %a) !dbg !4 {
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

; CHECK-LABEL: define i64 @line_zero
; CHECK-NOT: call void @llvm.prefetch

; ALLOW-LABEL: define i64 @line_zero
; ALLOW: call void @llvm.prefetch

define i64 @drifted_to_line_zero(ptr noundef %a) !dbg !10 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6, !dbg !11
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !11
  %v = load i64, ptr %a.gep, align 8, !dbg !12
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

; CHECK-LABEL: define i64 @drifted_to_line_zero
; CHECK-NOT: call void @llvm.prefetch

; ALLOW-LABEL: define i64 @drifted_to_line_zero
; ALLOW: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "linezero.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "line_zero", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 3, scope: !4)
; The load itself lost its location.
!9 = !DILocation(line: 0, scope: !4)
!10 = distinct !DISubprogram(name: "drifted_to_line_zero", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
; The address arithmetic lost its location; the load kept its own.
!11 = !DILocation(line: 0, scope: !10)
!12 = !DILocation(line: 34, column: 12, scope: !10)
