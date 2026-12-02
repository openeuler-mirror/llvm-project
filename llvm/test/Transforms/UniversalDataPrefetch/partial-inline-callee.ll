; The delinquent load lives in a callee that was not inlined, so nothing in the
; loop names the address it reads. The address is computable from the loop's
; induction variable all the same -- it is the callee's argument -- so the
; instructions that turn the argument into the address are cloned into the
; caller's loop and driven from an induction variable advanced by the prefetch
; distance.

; RUN: llvm-create-load-profile --output=%t.afdo --function=get:1:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @get(ptr noundef %b, i64 noundef %idx) noinline !dbg !10 {
entry:
  %off = shl nsw i64 %idx, 6, !dbg !12
  %gep = getelementptr inbounds i32, ptr %b, i64 %off, !dbg !12
  %v = load i32, ptr %gep, align 4, !dbg !12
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

; The callee itself is left alone.
; CHECK-LABEL: define i32 @get
; CHECK-NOT: call void @llvm.prefetch

; The address arithmetic from @get is rebuilt in @sum's loop, reading from an
; induction variable advanced by the prefetch distance rather than the current
; one, and the prefetch names the pointer that arithmetic produces. The clone
; carries neither `nsw` nor `inbounds`: it runs on an index the loop has not
; reached, so what the original could assume of its operands no longer holds.
; CHECK-LABEL: define i32 @sum
; CHECK: %iv_advanced = add i64 %i,
; CHECK: %[[SAFE:.*]] = select i1 %{{.*}}, i64 %iv_advanced, i64 %{{.*}}
; CHECK: %[[OFF:.*]] = shl i64 %[[SAFE]], 6
; CHECK: %[[GEP:.*]] = getelementptr i32, ptr %b, i64 %[[OFF]]
; CHECK: call void @llvm.prefetch.p0(ptr %[[GEP]],
; CHECK: call i32 @get(ptr %b, i64 %i)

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
