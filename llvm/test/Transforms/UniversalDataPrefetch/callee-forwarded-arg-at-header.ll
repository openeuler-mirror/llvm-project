; The prefetch for a Layer 2 candidate goes to the loop header, so every value
; it names has to be one that reaches the header. The address is not always
; something the clone built: where the callee's address slice forwards straight
; through to a parameter -- a pointer stored into a stack slot and read back,
; which is what an escaping aggregate temporary leaves behind -- there is
; nothing left to clone and the address is the value the call passes. The
; caller computes that value in the loop body, above the call and below the
; header, so a prefetch placed at the header would name a value defined after
; it.
;
; walk is that shape and has to be refused: the argument comes out of a call in
; the body, so there is no rebuilding it at the header either.
;
; walk_indexed is the same callee reached from an argument the caller does
; compute from its index. That one is rebuilt on the advanced index like any
; other IV-derived argument, and the prefetch stays.

; RUN: llvm-create-load-profile --output=%t.afdo --function=probe:4:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

declare ptr @next_row(ptr)

define i64 @probe(ptr noundef %row) noinline !dbg !10 {
entry:
  %slot = alloca ptr, align 8
  store ptr %row, ptr %slot, align 8, !dbg !11
  %base = load ptr, ptr %slot, align 8, !dbg !12
  %result = load i64, ptr %base, align 8, !dbg !13
  ret i64 %result
}

define i64 @walk(ptr noundef %cursor, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %row = call ptr @next_row(ptr %cursor)
  %v = call i64 @probe(ptr %row), !dbg !8
  %add = add nsw i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i64 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i64 %res
}

define i64 @walk_indexed(ptr noundef %rows, i64 noundef %n) !dbg !20 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %row = getelementptr inbounds i64, ptr %rows, i64 %i
  %v = call i64 @probe(ptr %row), !dbg !21
  %add = add nsw i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i64 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i64 %res
}

; CHECK-LABEL: define i64 @walk(
; CHECK-NOT: call void @llvm.prefetch

; CHECK-LABEL: define i64 @walk_indexed(
; CHECK: %safe_iv = select i1 %bound_check
; CHECK: %[[ROW:.*]] = getelementptr i64, ptr %rows, i64 %safe_iv
; CHECK: call void @llvm.prefetch.p0(ptr %[[ROW]]

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "walk.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "walk", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 24, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 3, column: 12, scope: !10)
!12 = !DILocation(line: 4, column: 12, scope: !10)
!13 = !DILocation(line: 5, column: 12, scope: !10)
!20 = distinct !DISubprogram(name: "walk_indexed", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!21 = !DILocation(line: 44, column: 12, scope: !20)
