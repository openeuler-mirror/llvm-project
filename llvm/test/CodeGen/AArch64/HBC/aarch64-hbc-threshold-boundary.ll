; RUN: llc -O2 -mtriple=aarch64-unknown-linux-gnu -enable-hbc -biased-branch-threshold=0.9  < %s 2>&1 | FileCheck %s --check-prefix=THR09
; RUN: llc -O2 -mtriple=aarch64-unknown-linux-gnu -enable-hbc -biased-branch-threshold=0.75 < %s 2>&1 | FileCheck %s --check-prefix=THR075
; RUN: llc -O2 -mtriple=aarch64-unknown-linux-gnu -enable-hbc -biased-branch-threshold=0.5  < %s 2>&1 | FileCheck %s --check-prefix=THR05
; RUN: llc -O2 -mtriple=aarch64-unknown-linux-gnu -enable-hbc -biased-branch-threshold=2.0  < %s 2>&1 | FileCheck %s --check-prefix=THR-NOCONVERT
; RUN: llc -O2 -mtriple=aarch64-unknown-linux-gnu -enable-hbc -biased-branch-threshold=-1.0 < %s 2>&1 | FileCheck %s --check-prefix=THR-ALLCONVERT

; Boundary (>=) behavior of -biased-branch-threshold. The HBC pass converts a
; conditional branch when max(P(taken), 1-P(taken)) >= threshold.
;
; Three functions, each with a conditional branch whose bias is a specific
; value, using branch_weights that realize that bias:
;   @branch_09  : weights 9:1 -> P(taken)=0.1, Bias = max(0.1, 0.9) = 0.9
;   @branch_075 : weights 3:1 -> P(taken)=0.25, Bias = max(0.25, 0.75) = 0.75
;   @branch_05  : weights 1:1 -> P(taken)=0.5, Bias = max(0.5, 0.5) = 0.5
;
; Each branch uses distinct callees in the two successors so the branch cannot
; be folded into a CSEL/CSINC (which would remove the conditional branch the
; pass needs to convert).
;
; Expected conversions at the boundary (Bias >= threshold):
;                threshold=0.9    threshold=0.75   threshold=0.5
;   branch_09    convert          convert          convert
;   branch_075   keep             convert          convert
;   branch_05    keep             keep             convert

declare void @sideeffect_a(i32)
declare void @sideeffect_b(i32)

define dso_local noundef i32 @branch_09(i32 noundef %a, i32 noundef %b) #0 !prof !1 {
; THR09-LABEL: branch_09:
; THR09: bc.ne
; THR075-LABEL: branch_09:
; THR075: bc.ne
; THR05-LABEL: branch_09:
; THR05: bc.ne
; THR-NOCONVERT-LABEL: branch_09:
; THR-NOCONVERT-NOT: bc.ne
; THR-ALLCONVERT-LABEL: branch_09:
; THR-ALLCONVERT: bc.ne
entry:
  %cmp = icmp eq i32 %a, %b
  br i1 %cmp, label %t, label %e, !prof !2
t:
  call void @sideeffect_a(i32 %a)
  ret i32 1
e:
  call void @sideeffect_b(i32 %b)
  ret i32 0
}

define dso_local noundef i32 @branch_075(i32 noundef %a, i32 noundef %b) #0 !prof !1 {
; THR09-LABEL: branch_075:
; THR09-NOT: bc.ne
; THR075-LABEL: branch_075:
; THR075: bc.ne
; THR05-LABEL: branch_075:
; THR05: bc.ne
; THR-NOCONVERT-LABEL: branch_075:
; THR-NOCONVERT-NOT: bc.ne
; THR-ALLCONVERT-LABEL: branch_075:
; THR-ALLCONVERT: bc.ne
entry:
  %cmp = icmp eq i32 %a, %b
  br i1 %cmp, label %t, label %e, !prof !3
t:
  call void @sideeffect_a(i32 %a)
  ret i32 1
e:
  call void @sideeffect_b(i32 %b)
  ret i32 0
}

define dso_local noundef i32 @branch_05(i32 noundef %a, i32 noundef %b) #0 !prof !1 {
; THR09-LABEL: branch_05:
; THR09-NOT: bc.ne
; THR075-LABEL: branch_05:
; THR075-NOT: bc.ne
; THR05-LABEL: branch_05:
; THR05: bc.ne
; THR-NOCONVERT-LABEL: branch_05:
; THR-NOCONVERT-NOT: bc.ne
; THR-ALLCONVERT-LABEL: branch_05:
; THR-ALLCONVERT: bc.ne
entry:
  %cmp = icmp eq i32 %a, %b
  br i1 %cmp, label %t, label %e, !prof !4
t:
  call void @sideeffect_a(i32 %a)
  ret i32 1
e:
  call void @sideeffect_b(i32 %b)
  ret i32 0
}

attributes #0 = { nounwind uwtable "target-features"="+hbc" }

!1 = !{!"function_entry_count", i64 100}
!2 = !{!"branch_weights", i32 9, i32 1}
!3 = !{!"branch_weights", i32 3, i32 1}
!4 = !{!"branch_weights", i32 1, i32 1}
