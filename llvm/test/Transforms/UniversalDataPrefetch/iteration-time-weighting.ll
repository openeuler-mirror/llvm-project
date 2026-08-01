; How far ahead to prefetch is latency divided by the time one iteration takes,
; so the iteration-time estimate has to describe one iteration of *this* loop.
; Loop::blocks() includes the blocks of nested loops, and counting those once
; each describes an iteration of the inner loop, not the outer one. An outer
; iteration that runs its inner loop many times then looks as cheap as one that
; has no inner loop at all, and the distance comes out scaled by the inner trip
; count -- far enough ahead that the line is evicted before the demand load
; reaches it.
;
; Weighting each block by its frequency relative to the header covers this: a
; nested block's frequency already includes the inner trip count.
;
; @flat and @nested run the identical outer loop over the identical array with
; the identical profile. @nested only adds an inner loop, which must not make
; its outer iteration look shorter than @flat's.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=flat:3:400:10000 --function=nested:3:400:10000
; RUN: opt -passes=universal-data-prefetch -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-iterations-ahead=256 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; The outer loop alone. 400 cycles of latency over a short iteration asks for a
; large distance, and nothing here says otherwise.
define i64 @flat(ptr noundef %a, i64 noundef %n) !dbg !4 {
entry:
  br label %outer

outer:
  %i = phi i64 [ 0, %entry ], [ %i.next, %outer ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %outer ]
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
  br i1 %ec, label %outer, label %exit

exit:
  ret i64 %acc.next
}

; The stride is 512 bytes, so this is 43 iterations ahead.
; CHECK-LABEL: define i64 @flat
; CHECK: add i64 %{{.*}}, 22016
; CHECK: call void @llvm.prefetch

; The same outer loop wrapped around an inner loop. One outer iteration now
; costs far more, so the same 400 cycles are covered by far fewer of them.
define i64 @nested(ptr noundef %a, i64 noundef %n, i64 noundef %m) !dbg !10 {
entry:
  br label %outer

outer:
  %i = phi i64 [ 0, %entry ], [ %i.next, %outer.latch ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %outer.latch ]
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
  br label %inner

inner:
  %j = phi i64 [ 0, %outer ], [ %j.next, %inner ]
  %isum = phi i64 [ %f8, %outer ], [ %isum.next, %inner ]
  %g1 = mul i64 %isum, 5
  %g2 = add i64 %g1, %j
  %g3 = mul i64 %g2, 5
  %isum.next = add i64 %g3, 11
  %j.next = add nuw nsw i64 %j, 1
  %iec = icmp slt i64 %j.next, %m
  br i1 %iec, label %inner, label %outer.latch

outer.latch:
  %acc.next = add i64 %acc, %isum.next
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %outer, label %exit

exit:
  ret i64 %acc.next
}

; 3 iterations ahead, not 43. Counting the inner block once per outer iteration
; instead of once per inner one is what produced the larger figure.
; CHECK-LABEL: define i64 @nested
; CHECK: add i64 %{{.*}}, 1536
; CHECK: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "nest.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "flat", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "nested", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 33, column: 12, scope: !10)
