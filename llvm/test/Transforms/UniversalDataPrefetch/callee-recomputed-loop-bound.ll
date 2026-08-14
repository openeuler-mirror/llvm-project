; A delinquent load inside a callee is prefetched by cloning the callee's
; address slice at the call site and advancing it. The advance has to be clamped
; to the loop's last induction value, because the clone contains real loads, and
; the partial-inline path asks canUseLoopEndValue for that value. It fails when
; the bound is recomputed in the body out of pointer PHIs an if-then branch
; updates -- the shape a loop over a container has when a call in the body may
; have reallocated it -- and the candidate was dropped there.
;
; What is available at the header is the same expression one iteration back,
; which rebuildAtHeader reconstructs from the PHIs that carry it. The Direction B
; path already falls back to it (see bound-recomputed-in-body.ll); the
; partial-inline path has to as well, or every caller shaped like this loses its
; prefetch.
;
; query_fixed_bound is the control: the same loop bounded by an argument, whose
; end value is available before the loop and needs no rebuild.

; RUN: llvm-create-load-profile --output=%t.afdo --function=probe:3:400:10000
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=100 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

%struct.item = type { i64, i64 }

define i64 @probe(ptr noundef %rep, ptr noundef %table, i64 noundef %hv) noinline !dbg !10 {
entry:
  %mask_gep = getelementptr inbounds i8, ptr %rep, i64 0, !dbg !11
  %mask = load i32, ptr %mask_gep, align 4, !dbg !11
  %hv_trunc = trunc i64 %hv to i32, !dbg !12
  %masked = and i32 %hv_trunc, %mask, !dbg !12
  %idx = zext i32 %masked to i64, !dbg !12
  %addr = getelementptr inbounds %struct.item, ptr %table, i64 %idx, !dbg !13
  %result = load i64, ptr %addr, align 8, !dbg !13
  ret i64 %result
}

declare void @maybe_grow(ptr %arg)

; Bound is a loop-invariant argument, available before the loop.
define i64 @query_fixed_bound(ptr noundef %rep, ptr noundef %table, ptr noundef %keys, i64 noundef %n) !dbg !4 {
entry:
  %cmp.entry = icmp sgt i64 %n, 0
  br i1 %cmp.entry, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %inc, %if.end ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %if.end ]
  %kgep = getelementptr inbounds i64, ptr %keys, i64 %i, !dbg !8
  %hv = load i64, ptr %kgep, align 8, !dbg !8
  %v = call i64 @probe(ptr %rep, ptr %table, i64 %hv), !dbg !8
  %need_grow = icmp eq i64 %v, 0
  br i1 %need_grow, label %if.then, label %if.end

if.then:
  call void @maybe_grow(ptr %rep), !dbg !8
  br label %if.end

if.end:
  %add = add nsw i64 %acc, %v
  %inc = add nuw i64 %i, 1
  %cmp = icmp slt i64 %inc, %n
  br i1 %cmp, label %loop, label %exit

exit:
  %res = phi i64 [ 0, %entry ], [ %add, %if.end ]
  ret i64 %res
}

; Bound is recomputed in the body from pointer PHIs the if-then updates, so it
; cannot be hoisted to the preheader and has to be rebuilt at the header.
define i64 @query_recomputed_bound(ptr noundef %rep, ptr noundef %table, ptr noundef %begin, ptr noundef %end, ptr noundef %keys) !dbg !20 {
entry:
  %cmp.entry = icmp ult ptr %begin, %end
  br i1 %cmp.entry, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %cur = phi ptr [ %begin, %loop.ph ], [ %cur.next, %if.end.b ]
  %end.phi = phi ptr [ %end, %loop.ph ], [ %end.merged, %if.end.b ]
  %i = phi i64 [ 0, %loop.ph ], [ %inc, %if.end.b ]
  %kgep = getelementptr inbounds i64, ptr %keys, i64 %i, !dbg !21
  %hv = load i64, ptr %kgep, align 8, !dbg !21
  %v = call i64 @probe(ptr %rep, ptr %table, i64 %hv), !dbg !21
  %need_grow = icmp eq i64 %v, 0
  br i1 %need_grow, label %if.then.b, label %if.end.b

if.then.b:
  call void @maybe_grow(ptr %rep), !dbg !21
  %end.reload = load ptr, ptr %end, align 8
  br label %if.end.b

if.end.b:
  %end.merged = phi ptr [ %end.reload, %if.then.b ], [ %end.phi, %loop ]
  %cur.next = getelementptr inbounds %struct.item, ptr %cur, i64 1
  %inc = add nuw i64 %i, 1
  %end.int = ptrtoint ptr %end.merged to i64
  %cur.int = ptrtoint ptr %cur.next to i64
  %span = sub i64 %end.int, %cur.int
  %items = ashr exact i64 %span, 4
  %cmp = icmp ult i64 %inc, %items
  br i1 %cmp, label %loop, label %exit

exit:
  %res = phi i64 [ 0, %entry ], [ %v, %if.end.b ]
  ret i64 %res
}

; CHECK-LABEL: define i64 @query_fixed_bound
; CHECK: call void @llvm.prefetch

; CHECK-LABEL: define i64 @query_recomputed_bound
; CHECK: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "bound.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "query_fixed_bound", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 2, column: 12, scope: !10)
!12 = !DILocation(line: 3, column: 12, scope: !10)
!13 = !DILocation(line: 4, column: 12, scope: !10)
!20 = distinct !DISubprogram(name: "query_recomputed_bound", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!21 = !DILocation(line: 23, column: 12, scope: !20)
