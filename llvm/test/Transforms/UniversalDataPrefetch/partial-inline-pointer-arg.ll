; What connects a callee's read to the loop's index need not be an integer. A
; loop over a container hands the callee the address of the element rather than
; its number, and the address is as much a function of the index as the number
; was -- `gep arr, i` rebuilt on the advanced index is the element iteration i+D
; passes. Refusing it left the candidate with no advanced argument at all, and
; the argument was then also the one computed in the loop body rather than
; before it, so it failed the dominance check and the load got nothing.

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

define i32 @sum(ptr noundef %arr, i64 noundef %n) !dbg !4 {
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

; CHECK-LABEL: define i32 @sum
; CHECK: %safe_iv = select i1 %bound_check
; CHECK: %[[ARG:.*]] = getelementptr i32, ptr %arr, i64 %safe_iv
; CHECK: %[[GEP:.*]] = getelementptr i32, ptr %[[ARG]], i64 3
; CHECK: call void @llvm.prefetch.p0(ptr %[[GEP]]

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
!12 = !DILocation(line: 2, column: 12, scope: !10)
