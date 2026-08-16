; The hash-table lookup this pass exists for chases three loads through the
; same pointer in the callee's entry block -- straight-line code that runs on
; every call.  But a callee that guards a load behind a branch is different:
; the slice is a pure data-flow extraction, so it drops the control flow that
; protected the load.  Cloning a conditionally-guarded intermediate load into
; the caller runs it on every iteration, including those where the original
; callee would have skipped it -- and the guard often exists because the
; pointer is null on that path, so the clone dereferences null + offset and
; faults.
;
; The predicate that tells the two apart is post-dominance: a load is safe to
; clone only if its block post-dominates the callee entry, i.e. every path
; from entry to exit runs it.  Here the second intermediate load is under a
; null check on the first load's result, so its block does not post-dominate
; entry and the candidate must be dropped.
;
; Shape:
;   p = obj->child          ; entry block, intermediate load — always runs
;   if (p == null) return 0
;   q = p->next             ; guarded block, intermediate load — null-deref
;   return q->value         ; deferred load (replaced by prefetch)

; RUN: llvm-create-load-profile --output=%t.afdo --function=probe:4:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=100 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

%struct.node = type { ptr, ptr }
%struct.leaf = type { i64, i64 }

; probe(obj):
;   p = obj->child          ; entry — intermediate load #1
;   if (p == null) return 0
;   q = p->next             ; not_null — intermediate load #2 (guarded)
;   return q->value         ; deferred load
define i64 @probe(ptr noundef %obj) noinline !dbg !10 {
entry:
  %gp = getelementptr inbounds %struct.node, ptr %obj, i64 0, i32 0, !dbg !11
  %p = load ptr, ptr %gp, align 8, !dbg !11
  %cmp = icmp eq ptr %p, null, !dbg !12
  br i1 %cmp, label %exit, label %not_null, !dbg !12

not_null:
  %gq = getelementptr inbounds %struct.node, ptr %p, i64 0, i32 1, !dbg !13
  %q = load ptr, ptr %gq, align 8, !dbg !13
  %gv = getelementptr inbounds %struct.leaf, ptr %q, i64 0, i32 1, !dbg !14
  %v = load i64, ptr %gv, align 8, !dbg !14
  ret i64 %v, !dbg !15

exit:
  ret i64 0, !dbg !16
}

define i64 @query(ptr noundef %obj, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %v = call i64 @probe(ptr %obj), !dbg !8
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
!1 = !DIFile(filename: "guarded.c", directory: "/tmp")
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
!13 = !DILocation(line: 4, column: 12, scope: !10)
!14 = !DILocation(line: 5, column: 12, scope: !10)
!15 = !DILocation(line: 6, column: 12, scope: !10)
!16 = !DILocation(line: 7, column: 12, scope: !10)

