; Advancing a callee's argument needs the caller's induction variable, and the
; way to ask for one refuses any loop that is not in loop-simplify form. Part of
; that form is dedicated exits -- exit blocks reached only from inside the loop
; -- and a counted loop under a guard does not have them: the guard's false edge
; lands on the same block the latch leaves to. That is the shape a `for` loop
; over a possibly-empty range has by the time this pass runs, and nothing
; between here and the end of the pipeline puts the extra block back.
;
; Exits are not what identifying an induction variable rests on; the preheader
; carries its initial value and the latch its step. This pass never inserts into
; an exit block either -- everything it emits goes into the header or the
; preheader -- so the question it asks is the narrower one, and a loop whose
; exit it shares with the guard still yields its IV.

; RUN: llvm-create-load-profile --output=%t.afdo --function=probe:1:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @probe(ptr noundef %b, i64 noundef %pos) noinline !dbg !10 {
entry:
  %gep = getelementptr inbounds i32, ptr %b, i64 %pos, !dbg !12
  %v = load i32, ptr %gep, align 4, !dbg !12
  ret i32 %v
}

; The latch leaves straight to %exit, which %entry also reaches when n <= 0.
define i32 @sum(ptr noundef %a, ptr noundef %b, i64 noundef %n, i64 noundef %mask) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit
loop.ph:
  br label %loop
loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %i
  %h = load i64, ptr %a.gep, align 8
  %pos = and i64 %h, %mask
  %v = call i32 @probe(ptr %b, i64 %pos), !dbg !8
  %add = add nsw i32 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  %res = phi i32 [ 0, %entry ], [ %add, %loop ]
  ret i32 %res
}

; CHECK-LABEL: define i32 @sum
; CHECK: %iv_advanced = add i64 %i,
; CHECK: %[[SAFE:.*]] = select i1 %{{.*}}, i64 %iv_advanced, i64 %{{.*}}
; CHECK: %[[AGEP:.*]] = getelementptr i64, ptr %a, i64 %[[SAFE]]
; CHECK: %[[H:.*]] = load i64, ptr %[[AGEP]]
; CHECK: %[[POS:.*]] = and i64 %[[H]], %mask
; CHECK: %[[BGEP:.*]] = getelementptr i32, ptr %b, i64 %[[POS]]
; CHECK: call void @llvm.prefetch.p0(ptr %[[BGEP]],
; CHECK: call i32 @probe(ptr %b, i64 %pos)

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "hash.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "sum", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 2, column: 12, scope: !10)
