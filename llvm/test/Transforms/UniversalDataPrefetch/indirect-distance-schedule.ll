; In b[a[i]] the address of the data prefetch is not known until a[] has been
; read, so the prefetch of b[] is preceded by a real read of a[] some distance
; ahead. That read is itself a load that can miss, and when the profile says it
; does, it needs a prefetch of its own.
;
; The distance of that second prefetch is what this tests. Issuing it at the
; same distance as the read it covers fetches the very line the read is about to
; touch, in the same iteration: no lead time, one wasted instruction per
; iteration. It has to be scheduled from the read's distance plus the index
; array's own latency, so the index prefetch always runs strictly further ahead
; than the data prefetch.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=gather:2:200:10000 --function=gather:3:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 \
; RUN:     -S < %s | FileCheck %s --check-prefix=CLONE
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-use-ring-buffer=true -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 \
; RUN:     -S < %s | FileCheck %s --check-prefix=RING

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @gather(ptr noundef %a, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %iv = phi i64 [ 0, %loop.ph ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !8
  %idx = load i32, ptr %a.gep, align 4, !dbg !8
  %idx.ext = sext i32 %idx to i64, !dbg !9
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !9
  %val = load i32, ptr %b.gep, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  %iv.next = add nuw nsw i64 %iv, 1
  %exitcond = icmp slt i64 %iv.next, %n
  br i1 %exitcond, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; Cloning the address computation reads a[] 104 iterations ahead. The prefetch
; that covers that read is 624 bytes, i.e. 156 elements, ahead -- the same 104,
; plus the 52 iterations that the index array's own 200-cycle latency costs.
; CLONE-LABEL: define i32 @gather
; CLONE: %[[IDXOFF:.*]] = add i64 %{{.*}}, 624
; CLONE: %[[IDXPTR:.*]] = getelementptr i8, ptr %a, i64 %[[IDXOFF]]
; CLONE: %iv_advanced = add i64 %iv, 104
; CLONE: call void @llvm.prefetch.p0(ptr %[[IDXPTR]],

; The ring buffer rounds the ahead-read up to 128 iterations, and the index
; prefetch follows it: 720 bytes is 180 elements, 128 + the same 52. The
; distance is not a multiple of the ring size -- it is the ring's distance plus
; a latency.
; RING-LABEL: define i32 @gather
; RING: %[[ROFF:.*]] = add i64 %{{.*}}, 720
; RING: getelementptr i8, ptr %a, i64 %[[ROFF]]
; RING: %iv_advanced = add i64 %iv, 128

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "gather.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "gather", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
