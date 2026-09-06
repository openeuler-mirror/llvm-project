; A prefetch asks the hardware either to keep the line or to drop it early. For
; a load answered from memory nearly every time there is nothing to keep: the
; line is gone before it is read again, and holding it only evicts a line that
; would have been reused. What settles it is not whether the source references
; the address again -- that question does not survive a function boundary, and a
; line re-read after eviction was not reused anyway -- but whether the access
; found anything in cache, which is what the profile records.
;
; The negative case here is answered by L3, not by L1: a load served near the
; core never becomes a candidate at all, so it cannot show that the hint is
; withheld. L3 is slow enough to be prefetched and near enough to be reuse.
;
; The two memory-answered functions straddle the default threshold rather than
; sitting at 100%, so the threshold's value is pinned from both sides and not
; merely its sign: from_memory is 90% and must be dropped, mostly_memory is 70%
; and must be kept. A profile is not evidence of streaming just by containing
; some memory accesses.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=from_memory:3:400:10000:600:0/0/1000/9000/0 \
; RUN:     --function=mostly_memory:3:400:10000:600:0/0/3000/7000/0 \
; RUN:     --function=from_remote:3:400:10000:600:0/0/0/0/10000 \
; RUN:     --function=from_l3:3:400:10000:600:0/0/10000/0/0 \
; RUN:     --function=no_levels:3:400:10000:600:0/0/0/0/0
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -S < %s | FileCheck %s
;
; The master switch takes the hint away again, leaving what the pass did before.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-use-streaming-hint=false \
; RUN:     -S < %s | FileCheck %s --check-prefix=OFF
;
; The threshold is a threshold, and -prefetch-streaming-share is the name that
; moves it. A share below from_memory's 90% still drops its line; a share above
; it keeps the very same load, on the very same profile.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-streaming-share=0.85 \
; RUN:     -S < %s | FileCheck %s --check-prefix=SHARE85
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-streaming-share=0.95 \
; RUN:     -S < %s | FileCheck %s --check-prefix=SHARE95
;
; At a threshold of zero every attributed profile clears it, which is the one
; setting at which having any evidence at all is what separates the loads: an
; unattributed profile is not a profile saying "none of it was in cache", and
; isStreamingLoad asks for a determined level before it asks anything else.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-streaming-share=0 \
; RUN:     -S < %s | FileCheck %s --check-prefix=SHARE0

target triple = "aarch64-unknown-linux-gnu"

; Nine accesses in ten reached DRAM, which is over the default threshold.
define i64 @from_memory(ptr noundef %a, i64 noundef %n) !dbg !4 {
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

; CHECK-LABEL: define i64 @from_memory
; CHECK: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 0, i32 1)
; OFF-LABEL: define i64 @from_memory
; OFF: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 3, i32 1)
; SHARE85-LABEL: define i64 @from_memory
; SHARE85: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 0, i32 1)
; SHARE95-LABEL: define i64 @from_memory
; SHARE95: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 3, i32 1)

; Seven accesses in ten reached DRAM. Three in ten found the line still there,
; and a line found three times in ten is a line worth keeping.
define i64 @mostly_memory(ptr noundef %a, i64 noundef %n) !dbg !14 {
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

; CHECK-LABEL: define i64 @mostly_memory
; CHECK: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 3, i32 1)
; SHARE85-LABEL: define i64 @mostly_memory
; SHARE85: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 3, i32 1)

; Answered by another socket's memory. Further away than DRAM, and just as
; absent from every cache this core owns, so it counts the same way.
define i64 @from_remote(ptr noundef %a, i64 noundef %n) !dbg !16 {
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %g = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !17
  %v = load i64, ptr %g, align 8, !dbg !17
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @from_remote
; CHECK: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 0, i32 1)
; OFF-LABEL: define i64 @from_remote
; OFF: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 3, i32 1)

; Slow enough to prefetch, but every access found the line in the last-level
; cache, which is the line still being there.
define i64 @from_l3(ptr noundef %a, i64 noundef %n) !dbg !10 {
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

; CHECK-LABEL: define i64 @from_l3
; CHECK: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 3, i32 1)
; SHARE0-LABEL: define i64 @from_l3
; SHARE0: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 0, i32 1)

; No sample's level was determined, which is the common case on hardware whose
; SPE emits no data-source packet. A spec with no level list at all means the
; older "all of it landed in DRAM", so the counts are written out as zeros.
; Nothing is known, so nothing is assumed and the line is kept.
define i64 @no_levels(ptr noundef %a, i64 noundef %n) !dbg !12 {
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

; CHECK-LABEL: define i64 @no_levels
; CHECK: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 3, i32 1)
; SHARE0-LABEL: define i64 @no_levels
; SHARE0: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 3, i32 1)

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "streaming.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "from_memory", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, spFlags: DISPFlagDefinition, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "from_l3", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, spFlags: DISPFlagDefinition, unit: !0)
!11 = !DILocation(line: 23, column: 12, scope: !10)
!12 = distinct !DISubprogram(name: "no_levels", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, spFlags: DISPFlagDefinition, unit: !0)
!13 = !DILocation(line: 43, column: 12, scope: !12)
!14 = distinct !DISubprogram(name: "mostly_memory", scope: !1, file: !1, line: 60, type: !5, scopeLine: 60, spFlags: DISPFlagDefinition, unit: !0)
!15 = !DILocation(line: 63, column: 12, scope: !14)
!16 = distinct !DISubprogram(name: "from_remote", scope: !1, file: !1, line: 80, type: !5, scopeLine: 80, spFlags: DISPFlagDefinition, unit: !0)
!17 = !DILocation(line: 83, column: 12, scope: !16)
