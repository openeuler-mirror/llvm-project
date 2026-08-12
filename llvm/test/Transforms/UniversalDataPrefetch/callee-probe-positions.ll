; A linear-probing table does not read one address, it reads a run of them until
; it finds the key or gives up, and unrolling the probe leaves the addresses of
; the first few merging into one PHI. Standing one arm in for that PHI prefetches
; the first probe and leaves the second to miss, which is the probe that runs
; whenever the first key does not match. Each arm is an address the callee reads
; on some path, so each is given a prefetch of its own, up to the number asked
; for.

; RUN: llvm-create-load-profile --output=%t.afdo --function=probe:5:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=100 \
; RUN:     -S < %s | FileCheck %s
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=100 -prefetch-probe-positions=1 \
; RUN:     -S < %s | FileCheck %s --check-prefix=ONE

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

@tbl = internal global [1024 x i64] zeroinitializer

; The probe loop, unrolled twice: the address the load reads is the first slot
; or the one after it.
define i64 @probe(i64 noundef %hv, i64 noundef %mask) noinline !dbg !10 {
entry:
  %p0 = and i64 %hv, %mask, !dbg !11
  %g0 = getelementptr inbounds [1024 x i64], ptr @tbl, i64 0, i64 %p0, !dbg !12
  %k0 = load i64, ptr %g0, align 8, !dbg !12
  %hit = icmp eq i64 %k0, %hv, !dbg !13
  br i1 %hit, label %found, label %next, !dbg !13

next:
  %n1 = add i64 %p0, 1, !dbg !14
  %p1 = and i64 %n1, %mask, !dbg !14
  br label %found, !dbg !14

found:
  %slot = phi i64 [ %p0, %entry ], [ %p1, %next ], !dbg !15
  %g = getelementptr inbounds [1024 x i64], ptr @tbl, i64 0, i64 %slot, !dbg !15
  %v = load i64, ptr %g, align 8, !dbg !15
  ret i64 %v
}

define i64 @query(ptr noundef %keys, i64 noundef %mask, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %kgep = getelementptr inbounds i64, ptr %keys, i64 %i
  %key = load i64, ptr %kgep, align 8
  %v = call i64 @probe(i64 %key, i64 %mask), !dbg !8
  %add = add nsw i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i64 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i64 %res
}

; Both probe positions are prefetched: the first slot the hash lands on, and the
; one after it that the callee reads when the first key does not match. The two
; arms are cloned separately, so the arithmetic leading to the second appears
; twice until CSE folds it.
; CHECK-LABEL: define i64 @query
; CHECK: %[[P0:.*]] = and i64 %key.pref, %mask
; CHECK: %[[G0:.*]] = getelementptr [1024 x i64], ptr @tbl, i64 0, i64 %[[P0]]
; CHECK: call void @llvm.prefetch.p0(ptr %[[G0]],
; CHECK: %[[N1:.*]] = add i64 %{{.*}}, 1
; CHECK: %[[P1:.*]] = and i64 %[[N1]], %mask
; CHECK: %[[G1:.*]] = getelementptr [1024 x i64], ptr @tbl, i64 0, i64 %[[P1]]
; CHECK: call void @llvm.prefetch.p0(ptr %[[G1]],

; Asked for one position, one is issued.
; ONE-LABEL: define i64 @query
; ONE: call void @llvm.prefetch.p0(
; ONE-NOT: call void @llvm.prefetch.p0(

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "probe.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "query", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 24, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 2, column: 12, scope: !10)
!12 = !DILocation(line: 3, column: 12, scope: !10)
!13 = !DILocation(line: 4, column: 12, scope: !10)
!14 = !DILocation(line: 5, column: 12, scope: !10)
!15 = !DILocation(line: 6, column: 12, scope: !10)
