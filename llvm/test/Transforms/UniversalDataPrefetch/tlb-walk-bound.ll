; A page walk is a chain of memory accesses laid on top of whatever level
; answered the load, and the model counts it as stall because in latency terms
; it is. -prefetch-max-tlbwalk-share asks the other question: whether a load
; whose wait is mostly page table is worth fetching for at all, given that a
; prefetch brings a line into cache and puts no translation anywhere.
;
; It is off by default, because measurement said no -- see
; universal-prefetcher-optimization.md §8. What the switch has to be is exact
; when it is asked for, so what is pinned here is the shape of the refusal.
;
; "Mostly" takes two conditions. A load that walks on one access in twenty walks
; too rarely for it to be what the load waits on, whatever its cache behaviour
; -- so there is a floor. And a load that walks often but misses cache more
; often is waiting on the data first -- so the walk must also outweigh the
; misses. Either condition alone turns away loads that are worth fetching for.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=translation_bound:3:50:10000:600:9500/0/500/0/0:4000 \
; RUN:     --function=cache_bound_walker:3:50:10000:600:3000/0/7000/0/0:4000 \
; RUN:     --function=light_walker:3:50:10000:600:9500/0/500/0/0:1000 \
; RUN:     --function=walker_no_levels:3:50:10000:600:0/0/0/0/0:4000
;
; The default refuses nothing, and every one of these loads is fetched for.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -S < %s | FileCheck %s --check-prefix=OFF
;
; Asked for, the refusal takes translation_bound and nothing else: the other
; three fail the floor, fail the comparison, or have no measured level to
; compare against.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-max-tlbwalk-share=0.15 \
; RUN:     -S < %s | FileCheck %s --check-prefix=T15
;
; Lowered under light_walker's one-in-ten, the floor is what was keeping it, and
; it goes. cache_bound_walker stays either way: nothing about the floor speaks
; to a load whose misses outweigh its walks.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-max-tlbwalk-share=0.05 \
; RUN:     -S < %s | FileCheck %s --check-prefix=T05

target triple = "aarch64-unknown-linux-gnu"

; Walks on two accesses in five; finds the line in L3 on one in twenty. What it
; waits on is the translation.
define i64 @translation_bound(ptr noundef %a, i64 noundef %n) !dbg !4 {
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %g = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !8
  %v = load i64, ptr %g, align 8, !dbg !8
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; OFF-LABEL: define i64 @translation_bound
; OFF: call void @llvm.prefetch.p0(
; T15-LABEL: define i64 @translation_bound
; T15-NOT: call void @llvm.prefetch
; T05-LABEL: define i64 @translation_bound
; T05-NOT: call void @llvm.prefetch

; Walks just as often, but reaches L3 on seven accesses in ten. The walk is real
; and it is not the larger half, so the line is still worth fetching.
define i64 @cache_bound_walker(ptr noundef %a, i64 noundef %n) !dbg !10 {
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %g = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !11
  %v = load i64, ptr %g, align 8, !dbg !11
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; OFF-LABEL: define i64 @cache_bound_walker
; OFF: call void @llvm.prefetch.p0(
; T15-LABEL: define i64 @cache_bound_walker
; T15: call void @llvm.prefetch.p0(
; T05-LABEL: define i64 @cache_bound_walker
; T05: call void @llvm.prefetch.p0(

; The same cache behaviour as translation_bound, and it walks on one access in
; ten rather than four. Too rare to be what the load is waiting on.
define i64 @light_walker(ptr noundef %a, i64 noundef %n) !dbg !12 {
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %g = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !13
  %v = load i64, ptr %g, align 8, !dbg !13
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; OFF-LABEL: define i64 @light_walker
; OFF: call void @llvm.prefetch.p0(
; T15-LABEL: define i64 @light_walker
; T15: call void @llvm.prefetch.p0(
; T05-LABEL: define i64 @light_walker
; T05-NOT: call void @llvm.prefetch

; Walks on two accesses in five, and no sample's level was determined. The share
; the walk has to outweigh is unmeasured, not zero, and a profile that says
; nothing about where the data came from is not a profile saying it came from
; nearby. Nothing is assumed and the load is kept.
define i64 @walker_no_levels(ptr noundef %a, i64 noundef %n) !dbg !14 {
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %g = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !15
  %v = load i64, ptr %g, align 8, !dbg !15
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; OFF-LABEL: define i64 @walker_no_levels
; OFF: call void @llvm.prefetch.p0(
; T15-LABEL: define i64 @walker_no_levels
; T15: call void @llvm.prefetch.p0(
; T05-LABEL: define i64 @walker_no_levels
; T05: call void @llvm.prefetch.p0(

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "tlbwalk.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "translation_bound", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, spFlags: DISPFlagDefinition, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "cache_bound_walker", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, spFlags: DISPFlagDefinition, unit: !0)
!11 = !DILocation(line: 23, column: 12, scope: !10)
!12 = distinct !DISubprogram(name: "light_walker", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, spFlags: DISPFlagDefinition, unit: !0)
!13 = !DILocation(line: 43, column: 12, scope: !12)
!14 = distinct !DISubprogram(name: "walker_no_levels", scope: !1, file: !1, line: 60, type: !5, scopeLine: 60, spFlags: DISPFlagDefinition, unit: !0)
!15 = !DILocation(line: 63, column: 12, scope: !14)
