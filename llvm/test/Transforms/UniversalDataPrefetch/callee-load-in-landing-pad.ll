; The case the blanket refusal of invoke-bearing callees was standing in for.
; Here the delinquent load is on the unwind path and its address is built from
; the landingpad's own value, so the slice that would be cloned into the caller
; contains a pad. A pad names the point an unwind edge arrives at; a copy of one
; anywhere else is not well-formed IR, and the value it produces does not exist
; on the caller's normal path at all.
;
; See callee-with-invoke.ll for the other half: an invoke elsewhere in the
; callee, which the clone never reaches and which is now let through.

; RUN: llvm-create-load-profile --output=%t.afdo --function=probe:2:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

%struct.item = type { i64, i64 }

declare void @may_throw()
declare i32 @__gxx_personality_v0(...)

define i64 @probe(ptr noundef %table, i64 noundef %hv) noinline personality ptr @__gxx_personality_v0 !dbg !10 {
entry:
  invoke void @may_throw() to label %cont unwind label %lpad, !dbg !11

cont:
  ret i64 0

lpad:
  %ex = landingpad { ptr, i32 } cleanup, !dbg !11
  %p = extractvalue { ptr, i32 } %ex, 0, !dbg !11
  %addr = getelementptr inbounds %struct.item, ptr %p, i64 %hv, !dbg !12
  %result = load i64, ptr %addr, align 8, !dbg !12
  ret i64 %result
}

define i64 @query(ptr noundef %table, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %v = call i64 @probe(ptr %table, i64 %i), !dbg !8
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

; CHECK-LABEL: define i64 @query
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "eh.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "query", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 2, column: 12, scope: !10)
!12 = !DILocation(line: 3, column: 12, scope: !10)
