; A prefetch cannot usefully run arbitrarily far ahead: the lines between it and
; the load that consumes them stay resident for the whole distance, and past the
; point where that working set outgrows the cache the line is evicted before the
; demand load arrives. That makes the cap the largest distance still worth
; issuing -- so a computed distance above it is reduced to it, the same way an
; over-long distance is reduced to half the trip count, rather than the load
; being dropped.
;
; The same loop is compiled twice. Uncapped it uses the 60 iterations its 400
; cycle latency asks for; capped at 16 it prefetches 16 ahead instead of not at
; all. Whether 16 iterations of lead time is enough to be worth the instruction
; remains the profitability model's call, made on the reduced distance.

; RUN: llvm-create-load-profile --output=%t.afdo --function=stride:4:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -S < %s | FileCheck %s --check-prefix=FULL
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-iterations-ahead=16 -S < %s | FileCheck %s --check-prefix=CAPPED

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i64 @stride(ptr noundef %a) !dbg !4 {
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
  %ec = icmp slt i64 %i.next, 4096
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; 60 iterations at a 512 byte stride.
; FULL-LABEL: define i64 @stride
; FULL: add i64 %{{.*}}, 30720
; FULL: call void @llvm.prefetch

; 16 iterations at the same stride, still issued.
; CAPPED-LABEL: define i64 @stride
; CAPPED: add i64 %{{.*}}, 8192
; CAPPED: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "cap.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "stride", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 5, column: 12, scope: !4)
