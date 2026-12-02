; Everything the cost model asks of a profile entry is a proportion of its
; samples: which level answered, how long the wait was, how often the walk
; happened. A proportion of one sample is either 0.000 or 1.000, so an entry
; holding a single DRAM access says the load comes from DRAM every time, waits
; the full latency every time, and has no measured behaviour to the contrary --
; not because that is what the load does, but because that is the only answer
; the arithmetic can return at that count. Such an entry clears every threshold
; the pass has, and it clears them by the largest margin of any entry in the
; corpus. See universal-prefetcher-optimization.md §14.13.
;
; -prefetch-min-profile-count is a floor on the count itself, which is the one
; thing no other switch can express. It is 0 by default, which admits any
; nonzero count and is what the pass did before it existed.

; The three differ only in how many samples back the same distribution: one L3
; access at 234 cycles, four of them, and ten thousand.
; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=one_sample:3:234:1:234:0/0/1/0/0 \
; RUN:     --function=few_samples:3:234:4:234:0/0/4/0/0 \
; RUN:     --function=many_samples:3:234:10000:234:0/0/10000/0/0
;
; The default is a floor of zero, and the count is not looked at: all three.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -S < %s | FileCheck %s --check-prefix=OFF
;
; A floor of two takes the single sample and nothing else. This is what says the
; switch is a threshold on the count rather than a refusal of small entries in
; general: four samples is still a small entry and it is still admitted.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-min-profile-count=2 \
; RUN:     -S < %s | FileCheck %s --check-prefix=C2
;
; A floor of five, the value the corpus census was taken at, takes both of the
; small entries and leaves the measured one.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-min-profile-count=5 \
; RUN:     -S < %s | FileCheck %s --check-prefix=C5

target triple = "aarch64-unknown-linux-gnu"

; One sample. Every share the model reads off it is 1.000.
define i64 @one_sample(ptr noundef %a, i64 noundef %n) !dbg !4 {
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

; OFF-LABEL: define i64 @one_sample
; OFF: call void @llvm.prefetch.p0(
; C2-LABEL: define i64 @one_sample
; C2-NOT: call void @llvm.prefetch
; C5-LABEL: define i64 @one_sample
; C5-NOT: call void @llvm.prefetch

; Four samples, all of them L3. Above a floor of two and below one of five.
define i64 @few_samples(ptr noundef %a, i64 noundef %n) !dbg !10 {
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

; OFF-LABEL: define i64 @few_samples
; OFF: call void @llvm.prefetch.p0(
; C2-LABEL: define i64 @few_samples
; C2: call void @llvm.prefetch.p0(
; C5-LABEL: define i64 @few_samples
; C5-NOT: call void @llvm.prefetch

; The same distribution, measured. Nothing the floor is for applies to it.
define i64 @many_samples(ptr noundef %a, i64 noundef %n) !dbg !12 {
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

; OFF-LABEL: define i64 @many_samples
; OFF: call void @llvm.prefetch.p0(
; C2-LABEL: define i64 @many_samples
; C2: call void @llvm.prefetch.p0(
; C5-LABEL: define i64 @many_samples
; C5: call void @llvm.prefetch.p0(

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "mincount.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "one_sample", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, spFlags: DISPFlagDefinition, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "few_samples", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, spFlags: DISPFlagDefinition, unit: !0)
!11 = !DILocation(line: 23, column: 12, scope: !10)
!12 = distinct !DISubprogram(name: "many_samples", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, spFlags: DISPFlagDefinition, unit: !0)
!13 = !DILocation(line: 43, column: 12, scope: !12)
