; -enable-universal-prefetcher displaces LoopDataPrefetch: the two sit in an
; if/else in AArch64PassConfig::addIRPasses, so turning the profile-driven pass
; on takes the constant-distance one out of the pipeline. On OpenVSwitch that
; displacement threw away measured gain that the profile-driven placements did
; not replace (universal-prefetcher-openswitch-optimization.md).
;
; -prefetch-keep-loop-data-prefetch composes the two instead: LoopDataPrefetch
; runs at its original position, ahead of the annotation and universal passes.
; It is off by default, so the first two RUN lines pin the shipped behaviour and
; the third pins the option.
;
; There is no profile here, so the universal prefetcher itself places nothing
; and every prfm in the output came from LoopDataPrefetch.

; LoopDataPrefetch alone, the default pipeline.
; RUN: llc -mtriple=arm64-apple-ios -mcpu=cyclone -max-prefetch-iters-ahead=100 \
; RUN:     -o - %s | FileCheck %s --check-prefix=LDP

; Universal prefetcher on, option off: the displacement, which is the default.
; RUN: llc -mtriple=arm64-apple-ios -mcpu=cyclone -max-prefetch-iters-ahead=100 \
; RUN:     -enable-universal-prefetcher -o - %s | FileCheck %s --check-prefix=NOLDP

; Both on: composition, so the constant-distance prefetch is back.
; RUN: llc -mtriple=arm64-apple-ios -mcpu=cyclone -max-prefetch-iters-ahead=100 \
; RUN:     -enable-universal-prefetcher -prefetch-keep-loop-data-prefetch \
; RUN:     -o - %s | FileCheck %s --check-prefix=LDP

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v64:64:64-v128:128:128-a0:0:64-n32:64-S128"

; LDP-LABEL: large_stride:
; LDP: prfm
; NOLDP-LABEL: large_stride:
; NOLDP-NOT: prfm
define void @large_stride(ptr nocapture %a, ptr nocapture readonly %b) {
entry:
  br label %for.body

for.body:
  %indvars.iv = phi i64 [ 0, %entry ], [ %indvars.iv.next, %for.body ]
  %arrayidx = getelementptr inbounds double, ptr %b, i64 %indvars.iv
  %0 = load double, ptr %arrayidx, align 8
  %add = fadd double %0, 1.000000e+00
  %arrayidx2 = getelementptr inbounds double, ptr %a, i64 %indvars.iv
  store double %add, ptr %arrayidx2, align 8
  %indvars.iv.next = add nuw nsw i64 %indvars.iv, 300
  %exitcond = icmp eq i64 %indvars.iv.next, 160000
  br i1 %exitcond, label %for.end, label %for.body

for.end:
  ret void
}
