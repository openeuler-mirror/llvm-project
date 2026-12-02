; Candidate ranking and -prefetch-top-n are both per function, so the hottest
; load in a function the program barely enters is selected on the same terms as
; the hottest load in the program. Nothing else the pass asks of a candidate is
; a question about the program: every gate reads an absolute quantity off the
; entry itself -- how slow, how often it missed, how often it walked -- and none
; of them can say that a load is a rounding error in the run it was profiled
; from. On 502.gcc_r that put ninety-four prefetches on loads accounting for
; 0.0066% of the program's samples at the median, against 15.84% on
; 523.xalancbmk_r, and it is what the regression there was traced to.
; See universal-prefetcher-optimization.md §23 and the spec at
; docs/superpowers/specs/2026-09-19-profile-count-share-gate-design.md.
;
; -prefetch-min-profile-count-share is that missing question. It is a fraction
; rather than a count because a count scales with how long the profiling run
; lasted: the same program sampled twice as long doubles every entry, and a
; floor that meant one thing before means another after.

; Three loads with the same latency and the same miss distribution, differing
; only in how many of the program's samples they hold: 100, 10000 and 990000
; out of 1000100.
; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=cold:3:400:100:600:0/0/0/100/0 \
; RUN:     --function=warm:3:400:10000:600:0/0/0/10000/0 \
; RUN:     --function=hot:3:400:990000:600:0/0/0/990000/0

; The denominator is the profile's, not the module's: it is every load sample
; the file holds, so under ThinLTO each backend module arrives at the same one
; and a load's share does not depend on where it was compiled. The annotator is
; the only part of the pair that opens the profile, so it is what records it.
; RUN: opt -passes=universal-prefetch-annotate -prefetch-profile-file=%t.afdo \
; RUN:     -S < %s | FileCheck %s --check-prefix=TOTAL
;
; TOTAL: !llvm.prefetch.profile.total = !{![[T:[0-9]+]]}
; TOTAL: ![[T]] = !{i64 1000100}

; Zero, the default, asks nothing and takes all three.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -S < %s | FileCheck %s --check-prefix=OFF

; A twentieth of a percent. cold holds 0.0100% and goes; warm holds 0.99990%
; and stays.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-min-profile-count-share=0.0005 \
; RUN:     -S < %s | FileCheck %s --check-prefix=SHARE05

; Five percent leaves only hot. warm holds a hundred times cold's samples and
; is refused beside it, which is what makes this a question about the program
; rather than about the size of the entry: no floor on the count itself can
; group those two and separate them from a third.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-min-profile-count-share=0.05 \
; RUN:     -S < %s | FileCheck %s --check-prefix=SHARE5

; Without the annotator there is no total, and an unknown denominator is not a
; denominator of zero: a share of it is undefined, not zero, so the gate has to
; leave the candidate alone rather than refuse it. Read the other way, a
; threshold of 5% would empty every module the annotation pass did not run on.
; Only @standalone carries its own !load_prof here, so only it is a candidate.
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-max-miss-density=0 -prefetch-preloop-count=0 \
; RUN:     -prefetch-min-profile-count-share=0.05 \
; RUN:     -S < %s | FileCheck %s --check-prefix=NOTOTAL

target triple = "aarch64-unknown-linux-gnu"

; 100 samples of 1000100: 0.0100% of the program.
define i64 @cold(ptr noundef %a, i64 noundef %n) !dbg !4 {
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

; OFF-LABEL: define i64 @cold
; OFF: call void @llvm.prefetch.p0(
; SHARE05-LABEL: define i64 @cold
; SHARE05-NOT: call void @llvm.prefetch
; SHARE5-LABEL: define i64 @cold
; SHARE5-NOT: call void @llvm.prefetch
; NOTOTAL-LABEL: define i64 @cold
; NOTOTAL-NOT: call void @llvm.prefetch

; 10000 samples of 1000100: 0.99990%.
define i64 @warm(ptr noundef %a, i64 noundef %n) !dbg !10 {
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

; OFF-LABEL: define i64 @warm
; OFF: call void @llvm.prefetch.p0(
; SHARE05-LABEL: define i64 @warm
; SHARE05: call void @llvm.prefetch.p0(
; SHARE5-LABEL: define i64 @warm
; SHARE5-NOT: call void @llvm.prefetch
; NOTOTAL-LABEL: define i64 @warm
; NOTOTAL-NOT: call void @llvm.prefetch

; 990000 samples of 1000100: 98.9901%. Above every threshold asked here.
define i64 @hot(ptr noundef %a, i64 noundef %n) !dbg !12 {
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

; OFF-LABEL: define i64 @hot
; OFF: call void @llvm.prefetch.p0(
; SHARE05-LABEL: define i64 @hot
; SHARE05: call void @llvm.prefetch.p0(
; SHARE5-LABEL: define i64 @hot
; SHARE5: call void @llvm.prefetch.p0(
; NOTOTAL-LABEL: define i64 @hot
; NOTOTAL-NOT: call void @llvm.prefetch

; Named by no profile, carrying its own annotation. Under the RUN lines that
; annotate, the annotator drops the metadata it did not write and this function
; has no candidate; under the one that does not, it is the only function that
; does, and no total exists for its 10000 samples to be a share of.
define i64 @standalone(ptr noundef %a, i64 noundef %n) !dbg !14 {
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %g = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !15
  %v = load i64, ptr %g, align 8, !dbg !15, !load_prof !16
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; NOTOTAL-LABEL: define i64 @standalone
; NOTOTAL: call void @llvm.prefetch.p0(

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "share.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "cold", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, spFlags: DISPFlagDefinition, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "warm", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, spFlags: DISPFlagDefinition, unit: !0)
!11 = !DILocation(line: 23, column: 12, scope: !10)
!12 = distinct !DISubprogram(name: "hot", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, spFlags: DISPFlagDefinition, unit: !0)
!13 = !DILocation(line: 43, column: 12, scope: !12)
!14 = distinct !DISubprogram(name: "standalone", scope: !1, file: !1, line: 60, type: !5, scopeLine: 60, spFlags: DISPFlagDefinition, unit: !0)
!15 = !DILocation(line: 63, column: 12, scope: !14)
!16 = !{i64 10000, i64 400, i64 600, i64 0, i64 0, i64 0, i64 10000, i64 0, i64 0}
