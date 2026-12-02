; A loop that misses on most of the little work it does is limited by memory
; throughput, not by the latency of a single load: the out-of-order window
; already holds enough independent misses to saturate the core, so a prefetch
; starts no transfer earlier and only adds instructions competing for the same
; resources. Measured on hardware, prefetching such a loop removed 91% of its
; cache misses and still ran 1.27x slower.
;
; @dense and @sparse have the identical access pattern and the identical profile;
; they differ only in how much unrelated arithmetic each iteration carries. That
; is the only input to the density heuristic, so it is the only thing that may
; change the outcome.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=dense:3:200:10000 --function=dense:4:200:10000 \
; RUN:     --function=sparse:3:200:10000 --function=sparse:4:200:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-iterations-ahead=64 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @dense(ptr noundef %a, ptr noundef %b, i32 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i32 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  %n.ext = zext i32 %n to i64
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
  %exitcond = icmp slt i64 %iv.next, %n.ext
  br i1 %exitcond, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; CHECK-LABEL: define i32 @dense
; CHECK-NOT: @llvm.prefetch

define i32 @sparse(ptr noundef %a, ptr noundef %b, i32 noundef %n) !dbg !10 {
entry:
  %cmp = icmp sgt i32 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  %n.ext = zext i32 %n to i64
  br label %loop

loop:
  %iv = phi i64 [ 0, %loop.ph ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !11
  %idx = load i32, ptr %a.gep, align 4, !dbg !11
  %idx.ext = sext i32 %idx to i64, !dbg !12
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !12
  %val = load i32, ptr %b.gep, align 4, !dbg !12
  %w1 = mul i32 %val, 3
  %w2 = add i32 %w1, 7
  %w3 = mul i32 %w2, 3
  %w4 = add i32 %w3, 7
  %w5 = mul i32 %w4, 3
  %w6 = add i32 %w5, 7
  %w7 = mul i32 %w6, 3
  %w8 = add i32 %w7, 7
  %w9 = mul i32 %w8, 3
  %w10 = add i32 %w9, 7
  %w11 = mul i32 %w10, 3
  %w12 = add i32 %w11, 7
  %w13 = mul i32 %w12, 3
  %w14 = add i32 %w13, 7
  %w15 = mul i32 %w14, 3
  %w16 = add i32 %w15, 7
  %w17 = mul i32 %w16, 3
  %w18 = add i32 %w17, 7
  %w19 = mul i32 %w18, 3
  %w20 = add i32 %w19, 7
  %w21 = mul i32 %w20, 3
  %w22 = add i32 %w21, 7
  %w23 = mul i32 %w22, 3
  %w24 = add i32 %w23, 7
  %w25 = mul i32 %w24, 3
  %w26 = add i32 %w25, 7
  %w27 = mul i32 %w26, 3
  %w28 = add i32 %w27, 7
  %w29 = mul i32 %w28, 3
  %w30 = add i32 %w29, 7
  %add = add nsw i32 %sum, %w30, !dbg !12
  %iv.next = add nuw nsw i64 %iv, 1
  %exitcond = icmp slt i64 %iv.next, %n.ext
  br i1 %exitcond, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

; CHECK-LABEL: define i32 @sparse
; CHECK: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "density.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "dense", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "sparse", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 32, column: 12, scope: !10)
!12 = !DILocation(line: 33, column: 12, scope: !10)
