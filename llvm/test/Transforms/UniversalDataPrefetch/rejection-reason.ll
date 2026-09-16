; The dump reported what the pass did and nothing about what it turned away.
; In a Release build with LLVM_FORCE_ENABLE_STATS off -- which is the build this
; work is measured in -- the NumSkipped* counters do not exist, so the reason a
; candidate was refused was recorded into storage that is compiled out. A
; census of 505.mcf_r found 53 candidates, 2 placed and 31 with a cache-miss
; share above 20%, and could not say which gate refused the other 51.
;
; Two loops over two arrays, both placed at the default settings. A knob then
; forces a refusal, and the refusal has to name the gate that fired. Two
; different knobs, because a `reason=` field that is a constant would pass
; against one: what is being pinned is that the field follows the gate.
;
; The line number is matched loosely. It is the useful half of the field --
; there are seven counters and sixty-odd refusal sites, so only the line
; identifies one `if` -- but pinning it here would make this test fail on any
; edit above the refusal.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=two_loops:2:200:10000 --function=two_loops:3:400:10000 \
; RUN:     --function=two_loops:12:200:10000 --function=two_loops:13:400:10000

; Defaults: placed, and nothing is rejected.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-verbose-dump -disable-output < %s 2>&1 \
; RUN:   | FileCheck %s --check-prefix=PLACED

; The profitability check refuses everything.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-indirect-threshold=1000000 \
; RUN:     -prefetch-verbose-dump -disable-output < %s 2>&1 \
; RUN:   | FileCheck %s --check-prefix=PROFIT

; The allowance is spent before the first candidate is looked at. Same loads,
; same profile, a different gate -- and the reason has to say so.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-budget-per-function=0 \
; RUN:     -prefetch-verbose-dump -disable-output < %s 2>&1 \
; RUN:   | FileCheck %s --check-prefix=BUDGET

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i64 @two_loops(ptr noundef %a, ptr noundef %b) !dbg !4 {
entry:
  br label %loop_a, !dbg !8

loop_a:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop_a ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop_a ]
  %off.a = shl nsw i64 %i, 6, !dbg !9
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off.a, !dbg !9
  %va = load i64, ptr %a.gep, align 8, !dbg !10
  %a1 = mul i64 %va, 3
  %a2 = add i64 %a1, 7
  %a3 = mul i64 %a2, 3
  %a4 = add i64 %a3, 7
  %a5 = mul i64 %a4, 3
  %a6 = add i64 %a5, 7
  %a7 = mul i64 %a6, 3
  %a8 = add i64 %a7, 7
  %acc.next = add i64 %acc, %a8
  %i.next = add nuw nsw i64 %i, 1, !dbg !9
  %ec.a = icmp slt i64 %i.next, 4096, !dbg !9
  br i1 %ec.a, label %loop_a, label %mid, !dbg !9

mid:
  br label %loop_b, !dbg !11

loop_b:
  %j = phi i64 [ 0, %mid ], [ %j.next, %loop_b ]
  %sum = phi i64 [ %acc.next, %mid ], [ %sum.next, %loop_b ]
  %off.b = shl nsw i64 %j, 6, !dbg !12
  %b.gep = getelementptr inbounds i64, ptr %b, i64 %off.b, !dbg !12
  %vb = load i64, ptr %b.gep, align 8, !dbg !13
  %b1 = mul i64 %vb, 3
  %b2 = add i64 %b1, 7
  %b3 = mul i64 %b2, 3
  %b4 = add i64 %b3, 7
  %b5 = mul i64 %b4, 3
  %b6 = add i64 %b5, 7
  %b7 = mul i64 %b6, 3
  %b8 = add i64 %b7, 7
  %sum.next = add i64 %sum, %b8
  %j.next = add nuw nsw i64 %j, 1, !dbg !12
  %ec.b = icmp slt i64 %j.next, 4096, !dbg !12
  br i1 %ec.b, label %loop_b, label %exit, !dbg !12

exit:
  ret i64 %sum.next
}

; PLACED-DAG: [Prefetch] placed in two_loops for loops.c:4
; PLACED-DAG: [Prefetch] placed in two_loops for loops.c:14
; PLACED-NOT: [Prefetch] rejected

; The rejection line carries the candidate's own profile figures, so a census
; can be grouped by reason without joining back to the candidate lines.
; PROFIT-DAG: [Prefetch] rejected in two_loops for loops.c:4 layer=loop count=10000 avg=400 {{.*}} reason=Profit@{{[0-9]+}}
; PROFIT-DAG: [Prefetch] rejected in two_loops for loops.c:14 layer=loop count=10000 avg=400 {{.*}} reason=Profit@{{[0-9]+}}
; PROFIT-NOT: [Prefetch] placed

; BUDGET-DAG: [Prefetch] rejected in two_loops for loops.c:4 {{.*}} reason=Budget@{{[0-9]+}}
; BUDGET-DAG: [Prefetch] rejected in two_loops for loops.c:14 {{.*}} reason=Budget@{{[0-9]+}}
; BUDGET-NOT: [Prefetch] placed

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "loops.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "two_loops", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 2, column: 3, scope: !4)
!9 = !DILocation(line: 3, column: 3, scope: !4)
!10 = !DILocation(line: 4, column: 12, scope: !4)
!11 = !DILocation(line: 12, column: 3, scope: !4)
!12 = !DILocation(line: 13, column: 3, scope: !4)
!13 = !DILocation(line: 14, column: 12, scope: !4)
