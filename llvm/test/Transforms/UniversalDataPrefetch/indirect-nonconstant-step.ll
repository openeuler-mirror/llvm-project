; analyzeIndirectAccess() accepted a loop's induction variable only when its
; recurrence stepped by a SCEVConstant, and a PHI it does not accept as the
; induction variable sinks the whole analysis. So a loop stepping by a value the
; loop only learns at run time was refused on the first line of
; tryIndirectPlacement(), whatever its address slice looked like.
;
; That is what keeps 505.mcf_r's heaviest indirect candidate out --
; pbeampp.c:135, `for( ; arc < *end_arc; arc += num_threads )` reading
; arc->tail->potential, count 47230 and a 0.267 miss rate. The direct
; SCEVAddRec path has never had this restriction. See the spec,
; 2026-09-17-nonconstant-indirect-step-design.md.
;
; Two loops differing in nothing but the step, so what is pinned is the step
; and not "the indirect path accepts more now".

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=scan_runtime_step:3:54:64769 \
; RUN:     --function=scan_const_step:3:54:64769

; Today's behaviour, and what the knob must leave untouched when it is off.
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-nonconstant-indirect-step=false \
; RUN:     -prefetch-verbose-dump -disable-output < %s 2>&1 \
; RUN:   | FileCheck %s --check-prefix=OFF

; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-nonconstant-indirect-step=true \
; RUN:     -prefetch-verbose-dump -disable-output < %s 2>&1 \
; RUN:   | FileCheck %s --check-prefix=ON

; And what it costs: the clamp's direction is a run-time value now, so the
; loop carries one more instruction -- and only where the step is not a
; constant. A constant step must come out of the pass exactly as it does today.
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-nonconstant-indirect-step=true \
; RUN:     -S < %s | FileCheck %s --check-prefix=IR

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

%struct.arc = type { i64, ptr, ptr, i64 }

; `arc += num_threads`: the recurrence is {%arc0,+,(32 * %nthreads)}, affine
; and loop-invariant in its step, but not constant -- and its sign is not known
; either, %nthreads being an argument, so the backedge-taken count is
; unpredictable. The bound still comes back, from the latch comparison rather
; than from the recurrence.
define i64 @scan_runtime_step(ptr %arc0, ptr %end, i64 %nthreads) #0 !dbg !4 {
entry:
  br label %loop, !dbg !8

loop:
  %arc = phi ptr [ %arc0, %entry ], [ %arc.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %tailp = getelementptr inbounds i8, ptr %arc, i64 8, !dbg !9
  %tail = load ptr, ptr %tailp, align 8, !dbg !9
  %pot = load i64, ptr %tail, align 8, !dbg !10
  %acc.next = add i64 %acc, %pot
  %arc.next = getelementptr inbounds %struct.arc, ptr %arc, i64 %nthreads, !dbg !8
  %ec = icmp ult ptr %arc.next, %end, !dbg !8
  br i1 %ec, label %loop, label %exit, !dbg !8

exit:
  ret i64 %acc.next
}

; The same loop stepping by one element. Nothing else about it differs.
define i64 @scan_const_step(ptr %arc0, ptr %end) #0 !dbg !14 {
entry:
  br label %loop, !dbg !18

loop:
  %arc = phi ptr [ %arc0, %entry ], [ %arc.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %tailp = getelementptr inbounds i8, ptr %arc, i64 8, !dbg !19
  %tail = load ptr, ptr %tailp, align 8, !dbg !19
  %pot = load i64, ptr %tail, align 8, !dbg !20
  %acc.next = add i64 %acc, %pot
  %arc.next = getelementptr inbounds %struct.arc, ptr %arc, i64 1, !dbg !18
  %ec = icmp ult ptr %arc.next, %end, !dbg !18
  br i1 %ec, label %loop, label %exit, !dbg !18

exit:
  ret i64 %acc.next
}

; The rejection is analyzeIndirectAccess()'s, and since
; 2026-09-18-indirect-refusal-attribution-design.md it says so itself rather
; than being charged to tryIndirectPlacement()'s first line. The line number is
; matched loosely: pinning it would break this test on any edit above the
; refusal.
; OFF-DAG: [Prefetch] rejected in scan_runtime_step for scan.c:4 {{.*}} reason=Indirect@{{[0-9]+}}
; OFF-DAG: [Prefetch] placed in scan_const_step for scan.c:14
; OFF-NOT: [Prefetch] placed in scan_runtime_step

; ON-DAG: [Prefetch] placed in scan_runtime_step for scan.c:4
; ON-DAG: [Prefetch] placed in scan_const_step for scan.c:14
; ON-NOT: reason=Indirect@

; IR-LABEL: define i64 @scan_runtime_step
; The sign of the step, decided once where the loop is entered ...
; IR: icmp slt i64 %{{[a-zA-Z0-9_.]+}}, 0
; IR: br label %loop
; ... and spent inside the loop on one instruction, folded into the clamp's
; existing comparison rather than duplicating it. The clamp's limit is the
; bound walked back by the offset, and walking a pointer back by a run-time
; offset needs that offset negated -- which is loop-invariant, so it is built
; before the loop and not here. Nothing between the loop's first instruction
; and the xor may negate anything.
; IR-NOT: sub i64 0,
; IR: xor i1

; IR-LABEL: define i64 @scan_const_step
; A constant step knows its own sign. Nothing here may gain an instruction,
; which is why this function comes last: IR-NOT runs to the end of the file.
; IR-NOT: xor i1

attributes #0 = { "target-cpu"="thunderx2t99" }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "scan.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "scan_runtime_step", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 2, column: 3, scope: !4)
!9 = !DILocation(line: 3, column: 3, scope: !4)
!10 = !DILocation(line: 4, column: 12, scope: !4)
!14 = distinct !DISubprogram(name: "scan_const_step", scope: !1, file: !1, line: 11, type: !5, scopeLine: 11, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!18 = !DILocation(line: 12, column: 3, scope: !14)
!19 = !DILocation(line: 13, column: 3, scope: !14)
!20 = !DILocation(line: 14, column: 12, scope: !14)
