; A call in a callee's address slice is cloned into the caller's loop and run
; there a second time. Running it again has to finish: a call that need not
; return would hang a loop that used to end, however pure it otherwise is.
;
; The loop-local path asks a call for willreturn before it clones it. The
; callee-slice path asked for nounwind and for reading no memory and stopped
; there, so a readnone nounwind call with no willreturn went in.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=probe_spin:2:400:10000 \
; RUN:     --function=probe_pure:2:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -S %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

declare i64 @spin(i64) memory(none) nounwind
declare i64 @pure(i64) memory(none) nounwind willreturn

define i64 @probe_spin(ptr noundef %t, i64 noundef %pos) noinline !dbg !10 {
entry:
  %k = call i64 @spin(i64 %pos), !dbg !12
  %gep = getelementptr inbounds i64, ptr %t, i64 %k, !dbg !12
  %v = load i64, ptr %gep, align 8, !dbg !12
  ret i64 %v
}

define i64 @probe_pure(ptr noundef %t, i64 noundef %pos) noinline !dbg !20 {
entry:
  %k = call i64 @pure(i64 %pos), !dbg !22
  %gep = getelementptr inbounds i64, ptr %t, i64 %k, !dbg !22
  %v = load i64, ptr %gep, align 8, !dbg !22
  ret i64 %v
}

; @spin need not return, so nothing of @probe_spin's slice is cloned here.
; CHECK-LABEL: define i64 @q_spin(
; CHECK-NOT: call i64 @spin(
; CHECK-NOT: @llvm.prefetch
define i64 @q_spin(ptr noundef %t, ptr noundef %idx, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %ph, label %exit
ph:
  br label %loop
loop:
  %i = phi i64 [ 0, %ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %ph ], [ %add, %loop ]
  %g = getelementptr inbounds i64, ptr %idx, i64 %i
  %p = load i64, ptr %g, align 8
  %v = call i64 @probe_spin(ptr %t, i64 %p), !dbg !8
  %add = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  %res = phi i64 [ 0, %entry ], [ %add, %loop ]
  ret i64 %res
}

; @pure differs only in that it says it returns, and its slice is cloned.
; CHECK-LABEL: define i64 @q_pure(
; CHECK: call i64 @pure(
; CHECK: call void @llvm.prefetch
define i64 @q_pure(ptr noundef %t, ptr noundef %idx, i64 noundef %n) !dbg !14 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %ph, label %exit
ph:
  br label %loop
loop:
  %i = phi i64 [ 0, %ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %ph ], [ %add, %loop ]
  %g = getelementptr inbounds i64, ptr %idx, i64 %i
  %p = load i64, ptr %g, align 8
  %v = call i64 @probe_pure(ptr %t, i64 %p), !dbg !18
  %add = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  %res = phi i64 [ 0, %entry ], [ %add, %loop ]
  ret i64 %res
}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "t.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "q_spin", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe_spin", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 3, column: 12, scope: !10)
!14 = distinct !DISubprogram(name: "q_pure", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!18 = !DILocation(line: 33, column: 12, scope: !14)
!20 = distinct !DISubprogram(name: "probe_pure", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!22 = !DILocation(line: 22, column: 12, scope: !20)
