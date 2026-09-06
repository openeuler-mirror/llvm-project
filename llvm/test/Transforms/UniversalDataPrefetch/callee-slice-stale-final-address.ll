; A write in the window that replaces a value only the final prefetch address
; is computed from costs a wasted prefetch and nothing else: llvm.prefetch
; does not fault on any address, stale or not. The refusal is about plain
; faulting loads at addresses the callee never computes, so this candidate
; survives it, and the read stays an ordinary load.

; RUN: llvm-create-load-profile --output=%t.afdo --function=read_through:0:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

@cur = internal global ptr null

define internal i32 @read_through() noinline !dbg !10 {
entry:
  %p = load ptr, ptr @cur, align 8, !dbg !12
  %f = getelementptr i8, ptr %p, i64 48, !dbg !12
  %x = load i32, ptr %f, align 4, !dbg !13
  ; A write anywhere in the callee is in the window at Layer 2, this one
  ; included -- a later iteration's read sees it. It replaces @cur, which
  ; nothing in the slice loads through.
  store ptr null, ptr @cur, align 8
  ret i32 %x
}

define i32 @sum2(i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %entry ], [ %add, %loop ]
  %v = call i32 @read_through(), !dbg !8
  %add = add nsw i32 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; The prefetch is issued and the root stays a plain load: only its value is
; stale, and only the prefetch address consumes it.
; CHECK-LABEL: define i32 @sum2
; CHECK:       load ptr, ptr @cur
; CHECK:       call void @llvm.prefetch.p0

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "stale-final.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "sum2", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "read_through", scope: !1, file: !1, line: 5, type: !11, scopeLine: 5, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DISubroutineType(types: !6)
!12 = !DILocation(line: 6, column: 12, scope: !10)
!13 = !DILocation(line: 5, column: 12, scope: !10)
