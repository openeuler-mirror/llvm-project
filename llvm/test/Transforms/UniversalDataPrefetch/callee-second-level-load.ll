; The counterpart to the loop-invariant pointer chase. Here the first load in
; the callee's slice reads ptrs[hv], and hv is the caller's induction variable,
; so the clone reads the entry an iteration the loop has not reached will read.
; That entry is a pointer, and nothing bounds it: the clamp holds the index
; inside ptrs, not the value stored there. Dereferencing it to get at the next
; field is a real fault, not a wrong address handed to llvm.prefetch, so the
; candidate has to be dropped rather than prefetched.
;
; This is what the second-level check exists for, and it stays rejected even
; though the loop-invariant chase alongside it is now allowed through.

; RUN: llvm-create-load-profile --output=%t.afdo --function=probe:3:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=100 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; probe(ptrs, hv):
;   p = ptrs[hv]          ; address is the advanced index -- clamped, so safe
;   q = p->next           ; address is a speculatively read pointer -- not safe
;   return q[3]
define i64 @probe(ptr noundef %ptrs, i64 noundef %hv) noinline !dbg !10 {
entry:
  %g1 = getelementptr inbounds ptr, ptr %ptrs, i64 %hv, !dbg !11
  %p = load ptr, ptr %g1, align 8, !dbg !11
  %g2 = getelementptr inbounds i8, ptr %p, i64 8, !dbg !12
  %q = load ptr, ptr %g2, align 8, !dbg !12
  %addr = getelementptr inbounds i64, ptr %q, i64 3, !dbg !13
  %result = load i64, ptr %addr, align 8, !dbg !13
  ret i64 %result
}

define i64 @query(ptr noundef %ptrs, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %v = call i64 @probe(ptr %ptrs, i64 %i), !dbg !8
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
!1 = !DIFile(filename: "callee.c", directory: "/tmp")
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
