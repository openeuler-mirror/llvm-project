; The caller reads the argument it passes -- `probe(arr[i])` -- and the callee
; opens by dereferencing it.  Clamping the advanced index bounds which slot of
; `arr` the clone reads, not what that slot holds, so the callee's own first
; load is a dereference of a value that came out of memory.  That is a real
; faulting load, and it is the 502.gcc_r segfault in volatile_refs_p:
;
;   ldur  x8, [x8, #-8]     ; the caller's chain, rebuilt on the advanced IV
;   ldrh  w8, [x8]          ; the callee slice's first load -- SIGSEGV
;   prfm  pldl1keep, [x19, x8]
;
; analyzeCalleeSlice() seeded Advanced = {IVArg} and Speculative = {}, so this
; load came out FromAdvanced -- speculative for whatever followed it, and
; itself allowed through as if it were first-level.  It is first-level only
; with respect to the callee; with respect to the code actually emitted it is
; second-level.  See 2026-09-20-callee-slice-speculative-arg-design.md.
;
; ldnf1 answers zero where an ordinary load would raise, and the only consumer
; of the address built on what it read is llvm.prefetch, which does not fault
; on any address -- so the candidate survives rather than being refused.
; callee-guarded-load-non-faulting.ll pins the same treatment for the other way
; a slice load can be one the callee would not have performed.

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

@tab = external global [0 x i64]

; probe(n):
;   code = *n              ; n is whatever arr[i] happened to hold
;   return tab[code]       ; deferred load
define i64 @probe(ptr noundef %n) noinline #0 !dbg !10 {
entry:
  %code = load i64, ptr %n, align 8, !dbg !12
  %ga = getelementptr inbounds [0 x i64], ptr @tab, i64 0, i64 %code, !dbg !13
  %v = load i64, ptr %ga, align 8, !dbg !13
  ret i64 %v, !dbg !13
}

define i64 @walk(ptr noundef %arr, i64 noundef %n) #0 !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %g = getelementptr inbounds ptr, ptr %arr, i64 %i
  %e = load ptr, ptr %g, align 8
  %v = call i64 @probe(ptr %e), !dbg !8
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

; The caller's own chain is rebuilt as an ordinary load -- the clamp keeps that
; one inside `arr`.  What it read is then dereferenced without faulting, and
; the prefetch is issued for the address built on that.
; CHECK-LABEL: define i64 @walk
; CHECK: call void @llvm.aarch64.sve.setffr()
; CHECK: %[[PG:.*]] = call <vscale x 2 x i1> @llvm.aarch64.sve.ptrue.nxv2i1(i32 1)
; CHECK: %[[VEC:.*]] = call <vscale x 2 x i64> @llvm.aarch64.sve.ldnf1.nxv2i64(<vscale x 2 x i1> %[[PG]], ptr %{{.*}})
; CHECK: %[[IDX:.*]] = extractelement <vscale x 2 x i64> %[[VEC]], i64 0
; CHECK: %[[GEP:.*]] = getelementptr {{.*}} i64 %[[IDX]]
; CHECK: call void @llvm.prefetch.p0(ptr %[[GEP]]

; With no non-faulting form to stand in for it there is nothing safe to emit
; and the candidate is given up.  It is not emitted as a plain load: that is
; the crash.
; OFF-LABEL: define i64 @walk
; OFF-NOT: call void @llvm.prefetch

attributes #0 = { "target-features"="+sve" }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "spec-arg.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "walk", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 14, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 3, column: 12, scope: !10)
!13 = !DILocation(line: 4, column: 12, scope: !10)
