; A PHI has no place in the caller's header -- the edges it merges do not reach
; there -- but that is a reason to stand a value in for it, not to give up on
; the load. A PHI outside any loop merges the arms of a branch the callee has
; already decided between, and every arm is an address the callee reads on some
; path: taking one of them prefetches a line the call may well ask for, and
; costs a line if it does not. A PHI inside a loop is refused as before. What it
; holds was walked to, one iteration at a time, and walking it here is the work
; the prefetch was supposed to get ahead of.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=get:4:400:10000 --function=get_loop:5:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=100 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @get(ptr noundef %b, i64 noundef %idx) noinline !dbg !10 {
entry:
  %c = icmp eq i64 %idx, 0, !dbg !12
  br i1 %c, label %then, label %else, !dbg !12

then:
  %off1 = shl nsw i64 %idx, 6, !dbg !13
  br label %merge, !dbg !13

else:
  %off2 = shl nsw i64 %idx, 5, !dbg !14
  br label %merge, !dbg !14

merge:
  %off = phi i64 [ %off1, %then ], [ %off2, %else ], !dbg !15
  %gep = getelementptr inbounds i32, ptr %b, i64 %off, !dbg !15
  %v = load i32, ptr %gep, align 4, !dbg !15
  ret i32 %v
}

define i32 @sum(ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %v = call i32 @get(ptr %b, i64 %i), !dbg !8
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

; One of the two arms is computed on the advanced induction variable and the
; prefetch is issued on it.
; CHECK-LABEL: define i32 @sum
; CHECK: %[[OFF:.*]] = shl i64 %safe_iv, 6
; CHECK: %[[GEP:.*]] = getelementptr i32, ptr %b, i64 %[[OFF]]
; CHECK: call void @llvm.prefetch.p0(ptr %[[GEP]]

; The same address behind a loop-carried PHI instead. Reaching what it holds
; means running the callee's loop, so the candidate is given up.
define i32 @get_loop(ptr noundef %b, i64 noundef %idx) noinline !dbg !20 {
entry:
  br label %walk

walk:
  %off = phi i64 [ %idx, %entry ], [ %next, %walk ], !dbg !21
  %k = phi i32 [ 0, %entry ], [ %k.next, %walk ]
  %next = add i64 %off, 3, !dbg !21
  %k.next = add i32 %k, 1
  %done = icmp eq i32 %k.next, 4
  br i1 %done, label %out, label %walk

out:
  %gep = getelementptr inbounds i32, ptr %b, i64 %off, !dbg !22
  %v = load i32, ptr %gep, align 4, !dbg !22
  ret i32 %v
}

define i32 @sum_loop(ptr noundef %b, i64 noundef %n) !dbg !24 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %v = call i32 @get_loop(ptr %b, i64 %i), !dbg !25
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

; CHECK-LABEL: define i32 @sum_loop
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "callee.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "sum", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "get", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 2, column: 7, scope: !10)
!13 = !DILocation(line: 3, column: 12, scope: !10)
!14 = !DILocation(line: 4, column: 12, scope: !10)
!15 = !DILocation(line: 5, column: 12, scope: !10)
!20 = distinct !DISubprogram(name: "get_loop", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!21 = !DILocation(line: 33, column: 12, scope: !20)
!22 = !DILocation(line: 35, column: 12, scope: !20)
!24 = distinct !DISubprogram(name: "sum_loop", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!25 = !DILocation(line: 43, column: 12, scope: !24)
