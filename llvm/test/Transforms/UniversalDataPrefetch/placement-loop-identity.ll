; `loop=` on the placement line exists to tell apart several loops in one
; function that prefetch the same source location -- omnetpp's findGateDesc has
; three, and a dump without this was read as one load prefetched three times.
;
; It printed the header block's name, which a release build does not have: value
; names are discarded, so in the very build the line was added for it came out as
; `loop=` and named nothing. Where the name is gone, the loop's own start line
; and nesting depth stand in for it.
;
; -discard-value-names is what a release build does to the module. It refuses
; textual IR -- there would be nothing to discard the names into -- so the second
; RUN line assembles first, which is also closer to the real case: the names are
; gone by the time the pass runs.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=two_loops:2:200:10000 --function=two_loops:3:400:10000 \
; RUN:     --function=two_loops:12:200:10000 --function=two_loops:13:400:10000
; RUN: llvm-as < %s -o %t.bc

; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-verbose-dump -disable-output < %s 2>&1 \
; RUN:   | FileCheck %s --check-prefix=NAMED

; RUN: opt -discard-value-names \
; RUN:     -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-verbose-dump -disable-output %t.bc 2>&1 \
; RUN:   | FileCheck %s --check-prefix=STRIPPED

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; Two loops, two arrays, one function. Their preheader branches carry different
; lines, which is what the fallback reads.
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

; With names, the header block names the loop.
; NAMED-DAG: [Prefetch] placed in two_loops for loops.c:4 {{.*}} loop=loop_a
; NAMED-DAG: [Prefetch] placed in two_loops for loops.c:14 {{.*}} loop=loop_b

; Without them, the loop's start line and depth do. The lines are the preheader
; branches' -- !8 for the first loop, !11 for the second -- not the loads'.
; STRIPPED-DAG: [Prefetch] placed in two_loops for loops.c:4 {{.*}} loop=hdr@2:d1
; STRIPPED-DAG: [Prefetch] placed in two_loops for loops.c:14 {{.*}} loop=hdr@12:d1

; And it is never empty, which is what the release dump showed.
; STRIPPED-NOT: loop={{ |$}}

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
