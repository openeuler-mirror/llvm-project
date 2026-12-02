; A load the callee reaches only under a branch cannot be cloned as a load --
; the slice keeps no control flow, so the clone would run it on every call,
; including the ones the guard was there to stop.  Where the load is an integer
; SVE can read it without faulting: ldnf1 answers zero where an ordinary load
; would raise, so the candidate survives without the branch coming with it.
;
; The zero is the wrong value and the address built on it is the wrong address,
; but the slice ends at llvm.prefetch, which does not fault on one.  A load
; consuming that value would, and cannot appear: it must be dominated by the
; guarded block, and nothing that block dominates post-dominates entry, so it
; arrives at the same check.
;
; Without the non-faulting form the whole candidate is dropped, which is what
; callee-guarded-load.ll pins down for the pointer case ldnf1 cannot cover.

; RUN: llvm-create-load-profile --output=%t.afdo --function=probe:3:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=100 \
; RUN:     -S < %s | FileCheck %s
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=100 \
; RUN:     -prefetch-use-non-faulting-loads=false \
; RUN:     -S < %s | FileCheck %s --check-prefix=OFF

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; probe(obj, n):
;   if (n == 0) return 0
;   off = obj[1]            ; guarded — an i64 the clone reads non-faultingly
;   return obj[off]         ; deferred load
define i64 @probe(ptr noundef %obj, i64 noundef %n) noinline #0 !dbg !10 {
entry:
  %cmp = icmp eq i64 %n, 0, !dbg !11
  br i1 %cmp, label %exit, label %live, !dbg !11

live:
  %go = getelementptr inbounds i64, ptr %obj, i64 1, !dbg !12
  %off = load i64, ptr %go, align 8, !dbg !12
  %ga = getelementptr inbounds i64, ptr %obj, i64 %off, !dbg !13
  %v = load i64, ptr %ga, align 8, !dbg !13
  ret i64 %v, !dbg !13

exit:
  ret i64 0, !dbg !14
}

define i64 @query(ptr noundef %obj, i64 noundef %n) #0 !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %v = call i64 @probe(ptr %obj, i64 %n), !dbg !8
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

; The guarded load comes out as the non-faulting sequence, and the address
; built on what it read is what the prefetch is issued for.
; CHECK-LABEL: define i64 @query
; CHECK: call void @llvm.aarch64.sve.setffr()
; CHECK: %[[PG:.*]] = call <vscale x 2 x i1> @llvm.aarch64.sve.ptrue.nxv2i1(i32 1)
; CHECK: %[[VEC:.*]] = call <vscale x 2 x i64> @llvm.aarch64.sve.ldnf1.nxv2i64(<vscale x 2 x i1> %[[PG]], ptr %{{.*}})
; CHECK: %[[IDX:.*]] = extractelement <vscale x 2 x i64> %[[VEC]], i64 0
; CHECK: %[[GEP:.*]] = getelementptr i64, ptr %obj, i64 %[[IDX]]
; CHECK: call void @llvm.prefetch.p0(ptr %[[GEP]]

; With the non-faulting form turned off there is nothing to stand in for the
; guarded load and the candidate is given up.
; OFF-LABEL: define i64 @query
; OFF-NOT: call void @llvm.prefetch

attributes #0 = { "target-features"="+sve" }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "guarded-nf.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "query", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 2, column: 12, scope: !10)
!12 = !DILocation(line: 3, column: 12, scope: !10)
!13 = !DILocation(line: 4, column: 12, scope: !10)
!14 = !DILocation(line: 5, column: 12, scope: !10)
