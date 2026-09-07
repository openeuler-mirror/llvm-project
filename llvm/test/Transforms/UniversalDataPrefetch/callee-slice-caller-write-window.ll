; The caller's loop is in the window too, at Layer 2: the clone at the loop
; header reads state that D more iterations of the body -- stores, calls to
; things other than the callee -- go on to change before the iteration the
; prefetch is for reads it.
;
; @sum4 is the half AA can answer: the location is named through a global,
; which belongs to no function, so the caller's store is asked about it
; directly. The load of the global feeds the address of another slice load,
; so the candidate is refused.
;
; @sum5 is the half it cannot: the location is named through the callee's own
; argument, and BasicAA refuses a query whose sides belong to different
; functions. Tainting it by any caller write at all would refuse the lookup
; this path exists for whenever the caller's loop stores anything AA cannot
; disambiguate from the callee's arguments, so the caller's write to an
; unrelated counter does not reach it and the candidate stands -- the residual
; trade, recorded in the spec, that state passed by argument and written by
; the caller is not protected.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=read_g:0:400:10000 \
; RUN:     --function=chase_arg:0:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

@g = internal global ptr null
@h2 = internal global ptr null
@counter = internal global i32 0

define internal i32 @read_g() noinline !dbg !10 {
entry:
  %p = load ptr, ptr @g, align 8, !dbg !12
  %q = load ptr, ptr %p, align 8, !dbg !12
  %v = load i32, ptr %q, align 4, !dbg !13
  ret i32 %v
}

define internal i32 @chase_arg(ptr noundef %a) noinline !dbg !20 {
entry:
  %q1 = load ptr, ptr %a, align 8, !dbg !22
  %q2 = load ptr, ptr %q1, align 8, !dbg !22
  %w = load i32, ptr %q2, align 4, !dbg !23
  ret i32 %w
}

define i32 @sum4(i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %ph, label %exit

ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %ph ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %ph ], [ %add, %loop ]
  %v = call i32 @read_g(), !dbg !8
  %add = add nsw i32 %acc, %v
  store ptr null, ptr @g, align 8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %loop ]
  ret i32 %res
}

define i32 @sum5(ptr noundef %a, i64 noundef %n) !dbg !14 {
entry:
  %cmp5 = icmp sgt i64 %n, 0
  br i1 %cmp5, label %ph5, label %exit5

ph5:
  br label %loop5

loop5:
  %i5 = phi i64 [ 0, %ph5 ], [ %i5.next, %loop5 ]
  %acc5 = phi i32 [ 0, %ph5 ], [ %add5, %loop5 ]
  %w = call i32 @chase_arg(ptr %a), !dbg !9
  %add5 = add nsw i32 %acc5, %w
  %cnt = load i32, ptr @counter, align 4
  %cnt1 = add i32 %cnt, 1
  store i32 %cnt1, ptr @counter, align 4
  %i5.next = add nuw nsw i64 %i5, 1
  %ec5 = icmp slt i64 %i5.next, %n
  br i1 %ec5, label %loop5, label %exit5

exit5:
  %res5 = phi i32 [ 0, %entry ], [ %add5, %loop5 ]
  ret i32 %res5
}

; The global-rooted candidate is refused; the argument-rooted one stands,
; its chase cloned on the values the callee is handed.
; CHECK-LABEL: define i32 @sum4
; CHECK-NOT:   call void @llvm.prefetch
; CHECK-LABEL: define i32 @sum5
; CHECK:       call void @llvm.prefetch.p0

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "caller-write.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "sum4", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 3, column: 12, scope: !14)
!10 = distinct !DISubprogram(name: "read_g", scope: !1, file: !1, line: 5, type: !11, scopeLine: 5, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DISubroutineType(types: !6)
!12 = !DILocation(line: 6, column: 12, scope: !10)
!13 = !DILocation(line: 5, column: 12, scope: !10)
!14 = distinct !DISubprogram(name: "sum5", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!20 = distinct !DISubprogram(name: "chase_arg", scope: !1, file: !1, line: 5, type: !21, scopeLine: 5, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!21 = !DISubroutineType(types: !6)
!22 = !DILocation(line: 6, column: 12, scope: !20)
!23 = !DILocation(line: 5, column: 12, scope: !20)
