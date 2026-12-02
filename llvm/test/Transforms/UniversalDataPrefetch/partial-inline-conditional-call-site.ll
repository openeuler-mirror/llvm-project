; The callee's slice is cloned into the loop header, where it runs on every
; iteration and reads what the call would read D iterations on. That is an
; address the program reads only if the call is made on every iteration that
; goes around. A call behind a test in the loop is made only where the test
; says the argument is good, and the header clone runs where it says nothing:
; @sum_guarded must get no clone.
;
; What is asked is whether the call's block dominates the latch, and not
; whether the call must execute. Must-execute also asks every instruction
; before the call to be sure to return, the call among them, so a callee with
; no `willreturn` -- @get has none, as almost no callee does before
; function-attrs has run -- refused @sum_every, where nothing is conditional.

; RUN: llvm-create-load-profile --output=%t.afdo --function=get:1:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=100 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @get(ptr noundef %base) noinline !dbg !10 {
entry:
  %gep = getelementptr inbounds i32, ptr %base, i64 3, !dbg !12
  %v = load i32, ptr %gep, align 4, !dbg !12
  ret i32 %v
}

; Called on every iteration: the clone goes in.
; CHECK-LABEL: define i32 @sum_every
; CHECK: loop:
; CHECK: %safe_iv = select i1 %bound_check
; CHECK: call void @llvm.prefetch.p0(
; CHECK: call i32 @get(
define i32 @sum_every(ptr noundef %arr, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %arg = getelementptr inbounds i32, ptr %arr, i64 %i, !dbg !8
  %v = call i32 @get(ptr %arg), !dbg !8
  %add = add nsw i32 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; Called only where %flags says the element is live: no clone.
; CHECK-LABEL: define i32 @sum_guarded
; CHECK-NOT: safe_iv
; CHECK-NOT: call void @llvm.prefetch
; CHECK: ret i32
define i32 @sum_guarded(ptr noundef %arr, ptr noundef %flags, i64 noundef %n) !dbg !14 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %latch ]
  %acc = phi i32 [ 0, %loop.ph ], [ %acc.next, %latch ]
  %f.gep = getelementptr inbounds i8, ptr %flags, i64 %i
  %f = load i8, ptr %f.gep, align 1
  %live = icmp ne i8 %f, 0
  br i1 %live, label %call, label %latch

call:
  %arg = getelementptr inbounds i32, ptr %arr, i64 %i, !dbg !15
  %v = call i32 @get(ptr %arg), !dbg !15
  %add = add nsw i32 %acc, %v
  br label %latch

latch:
  %acc.next = phi i32 [ %acc, %loop ], [ %add, %call ]
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %acc.next, %exit.loopexit ]
  ret i32 %res
}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "callee.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "sum_every", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "get", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 2, column: 12, scope: !10)
!14 = distinct !DISubprogram(name: "sum_guarded", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!15 = !DILocation(line: 24, column: 12, scope: !14)
