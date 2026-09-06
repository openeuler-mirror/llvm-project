; An inner loop of eight iterations has no lead time to give. A prefetch issued
; from inside it can be at most eight iterations along, which is a fraction of
; what a 400-cycle miss costs, and the iterations it does reach are the ones
; the loop was going to get to anyway. Halving the distance to fit the trip
; count, which is what a short loop with no enclosing loop is left with, buys
; so little here that the coverage check throws the candidate away.
;
; The enclosing loop has the lead time. What the inner loop reads is a row, a
; fixed span; where that span will be some number of *outer* iterations from
; now is an ordinary affine question in the outer loop's terms. So the prefetch
; leaves the inner loop: it is issued once per outer iteration, from the inner
; loop's preheader, and covers a whole row the inner loop has yet to reach.

; The profile's data sources are written out rather than left to the tool's
; default, which is that an omitted SOURCE means every sample came from DRAM.
; The hint this test checks for depends on that -- an all-DRAM load is one whose
; line is dropped -- so leaving it implicit would make the expectation below
; turn on a default spelled somewhere else.
; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=nest:4:400:100000:400:0/0/0/100000/0
; RUN: opt -mtriple=aarch64-unknown-linux-gnu -mcpu=hip09 \
; RUN:     -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 -prefetch-distance-factor=1.0 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @nest(ptr noundef %a, i64 noundef %n) !dbg !4 {
entry:
  br label %outer

outer:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sum.o = phi i32 [ 0, %entry ], [ %sum.done, %latch ]
  %row = mul i64 %i, 64
  br label %inner

inner:
  %j = phi i64 [ 0, %outer ], [ %j.next, %inner ]
  %sum.i = phi i32 [ %sum.o, %outer ], [ %add, %inner ]
  %off = add i64 %row, %j
  %gep = getelementptr inbounds i32, ptr %a, i64 %off, !dbg !8
  %v = load i32, ptr %gep, align 4, !dbg !8
  %add = add nsw i32 %sum.i, %v, !dbg !8
  %j.next = add nuw nsw i64 %j, 1
  %ec.i = icmp slt i64 %j.next, 8
  br i1 %ec.i, label %inner, label %latch

latch:
  %sum.done = phi i32 [ %add, %inner ]
  %i.next = add nuw nsw i64 %i, 1
  %ec.o = icmp slt i64 %i.next, %n
  br i1 %ec.o, label %outer, label %exit

exit:
  ret i32 %sum.done
}

; The prefetch is in the outer loop's body, not the inner loop's, and the row it
; covers is a whole number of outer iterations ahead of the one being read: four
; rows of 256 bytes each. The eight iterations of the inner loop read 32 bytes,
; which is within one line, so one prefetch covers the row. The profile puts
; every one of this load's accesses in DRAM, so the line it fetches is one
; nothing will find still resident and the prefetch is told to drop it early.
; CHECK-LABEL: define i32 @nest
; CHECK: outer:
; CHECK: %[[OFF:.*]] = add i64 %{{.*}}, 1024
; CHECK: %[[ADDR:.*]] = getelementptr i8, ptr %a, i64 %[[OFF]]
; CHECK: call void @llvm.prefetch.p0(ptr %[[ADDR]], i32 0, i32 0, i32 1)
; CHECK: inner:
; CHECK-NOT: call void @llvm.prefetch
; CHECK: latch:

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "nest.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "nest", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 5, column: 12, scope: !4)
