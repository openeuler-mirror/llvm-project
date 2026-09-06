; The window question is per location, not per callee. A lookup that writes
; its table's buckets -- a memoizing one, writing on the miss path -- writes
; nothing the slice reads through: not the table base the address is built
; from (passed in as an argument here, so not even a load in the slice), not
; the header field the mask comes out of at a different offset. The prefetch
; this path exists for survives the refusal unchanged: a directly tainted
; load whose own address is fine and whose stale value feeds only the final
; prefetch address is left as a plain load, llvm.prefetch not faulting on
; any address.

; RUN: llvm-create-load-profile --output=%t.afdo --function=lookup:0:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

@tab = internal global ptr null

define internal i32 @lookup(ptr noundef %t, i64 noundef %h) noinline !dbg !10 {
entry:
  %mask = load i64, ptr %t, align 8, !dbg !12
  %i = and i64 %h, %mask, !dbg !12
  %slot = getelementptr i64, ptr %t, i64 %i, !dbg !12
  %e = load i64, ptr %slot, align 8, !dbg !13
  ; The miss path writes a bucket: memory the slice never reads through.
  ; The slice reads %mask (the header at %t+0); the store writes %slot (a
  ; bucket at %t + 8*%h&%mask). AA cannot prove %i != 0, so the store may
  ; alias %mask's location and %mask is directly tainted -- but its address
  ; %t is an argument, not a load, so it is not at-risk, and the candidate
  ; survives.
  %miss = icmp eq i64 %e, 0
  br i1 %miss, label %fill, label %join

fill:
  store i64 1, ptr %slot, align 8
  br label %join

join:
  ret i32 1
}

define i32 @sum3(i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %ph, label %exit

ph:
  %t = load ptr, ptr @tab, align 8
  br label %loop

loop:
  %i = phi i64 [ 0, %ph ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %ph ], [ %add, %loop ]
  %v = call i32 @lookup(ptr %t, i64 %i), !dbg !8
  %add = add nsw i32 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %loop ]
  ret i32 %res
}

; CHECK-LABEL: define i32 @sum3
; CHECK:       call void @llvm.prefetch.p0

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "write-other.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "sum3", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "lookup", scope: !1, file: !1, line: 5, type: !11, scopeLine: 5, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DISubroutineType(types: !6)
!12 = !DILocation(line: 6, column: 12, scope: !10)
!13 = !DILocation(line: 5, column: 12, scope: !10)
