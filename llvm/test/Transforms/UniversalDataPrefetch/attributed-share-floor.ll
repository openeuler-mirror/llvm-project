; The slow latency a load is judged on is recovered from its mean: the mean is
; the slow accesses and the fast ones mixed in the proportion the per-level
; distribution gives, so subtracting the fast ones at an L1 hit and dividing by
; the slow share leaves the slow figure. That subtraction is a measurement only
; for the samples the profile placed at a level. Where most of them were never
; placed, the division multiplies a guess about them by one over the share, and
; a load that waits on its mean and no more is read as one that waits hundreds
; of cycles.
;
; -prefetch-min-attributed-share is the floor on the placed fraction below which
; the recovery does not run and the load is judged on its mean alone. All four
; loads below average 36 cycles or more over 10000 samples; they differ in how
; much of that was placed.
;
;   @placed     every sample placed, one in ten at DRAM. Recovered either way.
;   @thin       one sample in five placed, a quarter of those at DRAM.
;   @walks_only nothing placed, one sample in twenty walked the page tables.
;   @thin_slow  as @thin, with a mean of 120 -- slow enough on its mean.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=placed:3:36:10000:324:9000/0/0/1000/0 \
; RUN:     --function=thin:3:36:10000:324:1500/0/0/500/0 \
; RUN:     --function=walks_only:3:36:10000:324:0/0/0/0/0:500 \
; RUN:     --function=thin_slow:3:120:10000:400:1500/0/0/500/0

; At the default floor of one half, the thin loads are judged on their means.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -S < %s | FileCheck %s

; A floor of zero is the reading from before the option, which recovered from
; any evidence at all.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-min-attributed-share=0 \
; RUN:     -S < %s | FileCheck %s --check-prefix=ZERO

; The exposed stall of a load below the floor is its mean less an L1 hit, not
; the recovered figure: 116 for @thin_slow, which a floor of 200 refuses.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-min-exposed-stall=200 \
; RUN:     -S < %s | FileCheck %s --check-prefix=STALL

; The verbose dump reports the figures the gate decided on.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-verbose-dump \
; RUN:     -disable-output < %s 2>&1 | FileCheck %s --check-prefix=DUMP

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i64 @placed(ptr noundef %a, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !8
  %v = load i64, ptr %a.gep, align 8, !dbg !8
  %f1 = mul i64 %v, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %acc.next = add i64 %acc, %f8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; Fully placed, so the floor does not apply: its slow accesses take 324 and it
; is fetched for whatever the floor is.
; CHECK-LABEL: define i64 @placed
; CHECK: call void @llvm.prefetch
; ZERO-LABEL: define i64 @placed
; ZERO: call void @llvm.prefetch

define i64 @thin(ptr noundef %a, i64 noundef %n) !dbg !10 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !11
  %v = load i64, ptr %a.gep, align 8, !dbg !11
  %f1 = mul i64 %v, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %acc.next = add i64 %acc, %f8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; A fifth of the samples placed. Recovered, the quarter of those at DRAM would
; take 132 cycles and the load is fetched for; at the floor it is judged on its
; mean of 36, under -prefetch-min-latency, and is not.
; CHECK-LABEL: define i64 @thin
; CHECK-NOT: call void @llvm.prefetch
; ZERO-LABEL: define i64 @thin
; ZERO: call void @llvm.prefetch

define i64 @walks_only(ptr noundef %a, i64 noundef %n) !dbg !13 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !14
  %v = load i64, ptr %a.gep, align 8, !dbg !14
  %f1 = mul i64 %v, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %acc.next = add i64 %acc, %f8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; Nothing placed and one walk in twenty. Recovered by the walk share, the mean
; divides out to the clamp at 324; a walk places no sample at a level, so at the
; floor the load is its mean and nothing more.
; CHECK-LABEL: define i64 @walks_only
; CHECK-NOT: call void @llvm.prefetch
; ZERO-LABEL: define i64 @walks_only
; ZERO: call void @llvm.prefetch

define i64 @thin_slow(ptr noundef %a, i64 noundef %n) !dbg !16 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !17
  %v = load i64, ptr %a.gep, align 8, !dbg !17
  %f1 = mul i64 %v, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %acc.next = add i64 %acc, %f8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; Slow enough on its mean, so fetched for at the default stall floor. Its
; exposed stall is the mean less an L1 hit, 116 -- not the recovered 400 billed
; to every access, which is what a slow figure taken past the floor and a share
; withheld by it would multiply to.
; CHECK-LABEL: define i64 @thin_slow
; CHECK: call void @llvm.prefetch
; STALL-LABEL: define i64 @thin_slow
; STALL-NOT: call void @llvm.prefetch
; DUMP: candidate in thin_slow {{.*}} slowlat=120.0 exposed=116.0

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "floor.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "placed", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "thin", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 33, column: 12, scope: !10)
!13 = distinct !DISubprogram(name: "walks_only", scope: !1, file: !1, line: 60, type: !5, scopeLine: 60, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!14 = !DILocation(line: 63, column: 12, scope: !13)
!16 = distinct !DISubprogram(name: "thin_slow", scope: !1, file: !1, line: 90, type: !5, scopeLine: 90, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!17 = !DILocation(line: 93, column: 12, scope: !16)
