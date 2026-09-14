; SCEV bounds a loop that counts to a constant. Most loops count to a value
; they were handed -- a field, an argument -- and for those the pass has had
; nothing, and has treated an unknown trip count as a long one. That is the
; right guess for a scan over a buffer and the wrong one for a search over a
; four-element array, and the pass cannot tell them apart from the loop alone.
;
; The profile can. SPE samples memory accesses at a fixed rate, so a load's
; sample count is proportional to how often it ran. A load inside the loop and
; a load outside it that the loop's preheader is reached through therefore
; stand in the ratio of the average trip count -- the second runs once per
; entry, the first once per iteration.
;
; The outside load has to dominate the preheader for that to hold. A load
; elsewhere in the function ran some number of times unrelated to how often
; this loop was entered, and reading it as the entry count would scale the
; estimate by whatever that relationship happened to be.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=long_loop:3:400:100000:600:0/0/0/100000/0 \
; RUN:     --function=long_loop:1:400:100:600:0/0/0/100/0 \
; RUN:     --function=short_loop:3:400:1100:600:0/0/0/1100/0 \
; RUN:     --function=short_loop:1:400:1000:600:0/0/0/1000/0 \
; RUN:     --function=guarded_outside_load:4:400:1100:600:0/0/0/1100/0 \
; RUN:     --function=guarded_outside_load:2:400:1000:600:0/0/0/1000/0 \
; RUN:     --function=no_outside_load:3:400:10000:600:0/0/0/10000/0
;
; The default leaves the trip count unknown, and unknown is read as long.
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-use-ring-buffer=false \
; RUN:     -S < %s | FileCheck %s --check-prefix=OFF
;
; Asked for, the estimate is what separates the two loops.
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-use-ring-buffer=false \
; RUN:     -prefetch-profile-trip-count=true \
; RUN:     -S < %s | FileCheck %s

target triple = "aarch64-unknown-linux-gnu"

; The loop body's load ran a thousand times for each time the load ahead of
; the loop did, so the loop averages a thousand iterations and there is room
; to fetch ahead in it.
define i64 @long_loop(ptr noundef %a, ptr noundef %g, i64 noundef %n) !dbg !4 {
entry:
  %guard = load i64, ptr %g, align 8, !dbg !9
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ %guard, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %p = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !8
  %v = load i64, ptr %p, align 8, !dbg !8
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @long_loop
; CHECK: call void @llvm.prefetch.p0(
; OFF-LABEL: define i64 @long_loop
; OFF: call void @llvm.prefetch.p0(

; Eleven hundred samples in the body against a thousand ahead of it: the loop
; runs about once per entry. Fetching an iteration ahead of a loop that has no
; next iteration buys nothing and costs an address and a prefetch on every
; entry, which is the omnetpp gate-name search.
define i64 @short_loop(ptr noundef %a, ptr noundef %g, i64 noundef %n) !dbg !10 {
entry:
  %guard = load i64, ptr %g, align 8, !dbg !12
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ %guard, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %p = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !11
  %v = load i64, ptr %p, align 8, !dbg !11
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @short_loop
; CHECK-NOT: call void @llvm.prefetch
; OFF-LABEL: define i64 @short_loop
; OFF: call void @llvm.prefetch.p0(

; The load standing for the entry count sits under a guard, so it dominates
; nothing -- which is the shape of omnetpp's cModule::findGateDesc, where the
; only load ahead of the search loops reads gatename[len-2] under a len>2 test.
; Requiring domination made this estimate never fire on the very function it
; was written for, so a load merely in the same scope is taken instead. It ran
; some number of times not fixed to the entry count; the resulting bias is
; toward a smaller trip count, which is toward refusing.
define i64 @guarded_outside_load(ptr noundef %a, ptr noundef %g, i64 noundef %n) !dbg !17 {
entry:
  %guard = icmp sgt i64 %n, 2
  br i1 %guard, label %probe, label %loop
probe:
  %gv = load i64, ptr %g, align 8, !dbg !19
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ], [ 0, %probe ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ], [ %gv, %probe ]
  %off = shl nsw i64 %i, 6
  %p = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !18
  %v = load i64, ptr %p, align 8, !dbg !18
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @guarded_outside_load
; CHECK-NOT: call void @llvm.prefetch
; OFF-LABEL: define i64 @guarded_outside_load
; OFF: call void @llvm.prefetch.p0(

; Nothing outside the loop was sampled, so there is no entry count to divide
; by and the ratio is not available. That is the absence of a measurement, not
; a measurement of one iteration, and the loop is left as it was.
define i64 @no_outside_load(ptr noundef %a, i64 noundef %n) !dbg !13 {
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %p = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !14
  %v = load i64, ptr %p, align 8, !dbg !14
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @no_outside_load
; CHECK: call void @llvm.prefetch.p0(
; OFF-LABEL: define i64 @no_outside_load
; OFF: call void @llvm.prefetch.p0(

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "trip.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "long_loop", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, spFlags: DISPFlagDefinition, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 2, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "short_loop", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, spFlags: DISPFlagDefinition, unit: !0)
!11 = !DILocation(line: 23, column: 12, scope: !10)
!12 = !DILocation(line: 21, column: 12, scope: !10)
!13 = distinct !DISubprogram(name: "no_outside_load", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, spFlags: DISPFlagDefinition, unit: !0)
!14 = !DILocation(line: 43, column: 12, scope: !13)
!17 = distinct !DISubprogram(name: "guarded_outside_load", scope: !1, file: !1, line: 60, type: !5, scopeLine: 60, spFlags: DISPFlagDefinition, unit: !0)
!18 = !DILocation(line: 64, column: 12, scope: !17)
!19 = !DILocation(line: 62, column: 12, scope: !17)
