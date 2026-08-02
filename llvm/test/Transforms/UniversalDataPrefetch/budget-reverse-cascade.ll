; In dat[mid[a[i]]] the prefetch covering the clone's read of mid[] is a second
; clone, which reads a[] further ahead than the first one does. The prefetch
; covering a[] is scheduled from whichever read of it runs furthest ahead, so it
; follows that second clone rather than the data prefetch.
;
; When the allowance runs out the deep prefetch is the first thing given up, and
; with it goes the read that was pulling a[]'s prefetch out. Nothing reads the
; slice that far ahead any more, so leaving a[]'s prefetch where it was fetches a
; line the loop will not reach for another 41 iterations -- long enough for it to
; be evicted again before the read that wanted it. Dropping a prefetch has to
; reschedule the ones that were placed to feed it.
;
; -prefetch-top-n=1 leaves only the load at the end of the chain a candidate, so
; what is generated is one schedule rather than three overlapping ones.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=chain3:3:150:10000 \
; RUN:     --function=chain3:4:250:10000 \
; RUN:     --function=chain3:5:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-top-n=1 -prefetch-use-ring-buffer=false \
; RUN:     -prefetch-max-miss-density=0 -prefetch-distance-factor=1.0 \
; RUN:     -prefetch-budget-per-function=40 \
; RUN:     -S < %s | FileCheck %s --check-prefix=ROOM
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-top-n=1 -prefetch-use-ring-buffer=false \
; RUN:     -prefetch-max-miss-density=0 -prefetch-distance-factor=1.0 \
; RUN:     -prefetch-budget-per-function=15 \
; RUN:     -S < %s | FileCheck %s --check-prefix=TIGHT

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

@mid = internal global [4096 x i32] zeroinitializer
@dat = internal global [4096 x i32] zeroinitializer

define i32 @chain3(ptr noundef %a, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !8
  %i1 = load i32, ptr %a.gep, align 4, !dbg !8
  %i1.ext = sext i32 %i1 to i64, !dbg !9
  %m.gep = getelementptr inbounds i32, ptr @mid, i64 %i1.ext, !dbg !9
  %i2 = load i32, ptr %m.gep, align 4, !dbg !9
  %i2.ext = sext i32 %i2 to i64, !dbg !10
  %d.gep = getelementptr inbounds i32, ptr @dat, i64 %i2.ext, !dbg !10
  %val = load i32, ptr %d.gep, align 4, !dbg !10
  %add = add nsw i32 %sum, %val, !dbg !10
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; With room for all three: the data prefetch reads the slice 65 ahead, the deep
; prefetch's clone reads a[] at 106, and a[]'s own prefetch follows that one --
; 524 bytes is 131 elements, the 106 plus the 25 iterations a[]'s 150-cycle
; latency costs.
; ROOM-LABEL: define i32 @chain3
; ROOM: %[[ROFF:.*]] = add i64 %{{.*}}, 524
; ROOM: %[[RGEP:.*]] = getelementptr i8, ptr %a, i64 %[[ROFF]]
; ROOM: %iv_advanced = add i64 %iv, 65
; ROOM: %iv_advanced1 = add i64 %iv, 106
; ROOM: call void @llvm.prefetch.p0(ptr %m.gep.deep,
; ROOM: call void @llvm.prefetch.p0(ptr %[[RGEP]],

; Too tight for the deep prefetch. The data prefetch keeps its distance, and
; a[]'s prefetch comes back in to 360 bytes -- 90 elements, the data prefetch's
; own 65 plus the same 25 -- because the read at 106 is no longer there.
; TIGHT-LABEL: define i32 @chain3
; TIGHT: %[[TOFF:.*]] = add i64 %{{.*}}, 360
; TIGHT: %[[TGEP:.*]] = getelementptr i8, ptr %a, i64 %[[TOFF]]
; TIGHT: %iv_advanced = add i64 %iv, 65
; TIGHT: call void @llvm.prefetch.p0(ptr %[[TGEP]],
; TIGHT-NOT: %m.gep.deep

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "chain.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "chain3", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
!10 = !DILocation(line: 6, column: 12, scope: !4)
