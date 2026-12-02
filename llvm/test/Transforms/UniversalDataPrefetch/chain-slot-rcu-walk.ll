; The chain direction follows the RCU idiom's pointer walk: the link is
; loaded as a pointer-width integer and inttoptr'd back into the pointer the
; next iteration starts from. The cast reinterprets the bits and computes
; nothing, so it is part of the projection like a width cast, and the copy's
; result is cast back the same way before the prefetch indexes from it.
;
; Both loops leave before the link load on a key match, so the load is not
; guaranteed to execute and nothing masks the walk. What is left:
;
;   @guarded   -- the walk is rotated: the entry block tests the first node
;                 non-null and the latch tests every next one, so the PHI
;                 only ever holds a checked pointer and the copy is a plain
;                 load (atomic, with the original's ordering) even without
;                 SVE. The entry test is one block above the preheader
;                 loop-simplify inserts, which is the case this pins;
;   @unguarded -- the latch tests something other than the pointer, so only
;                 SVE's non-faulting read can stand in for the copy.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=guarded:6:79:100000:200:90000/10000/0/0/0 \
; RUN:     --function=unguarded:6:79:100000:200:90000/10000/0/0/0
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-chain-pipeline -prefetch-include-l2 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; CHECK-LABEL: define i64 @guarded
; CHECK: loop:
; CHECK-NOT: setffr
; CHECK: %chain.proj = getelementptr inbounds i8, ptr %p, i64 8
; CHECK-NEXT: %chain.copy = load atomic i64, ptr %chain.proj acquire, align 8
; CHECK-NEXT: %chain.seed = inttoptr i64 %chain.copy to ptr
; CHECK-NEXT: %chain.proj1 = getelementptr inbounds i8, ptr %chain.seed, i64 8
; CHECK-NEXT: call void @llvm.prefetch.p0(ptr %chain.proj1, i32 0, i32 1, i32 1)
define i64 @guarded(ptr noundef %head, i64 %key) #0 !dbg !4 {
entry:
  %h = load atomic i64, ptr %head acquire, align 8
  %first = inttoptr i64 %h to ptr
  %empty = icmp eq ptr %first, null
  br i1 %empty, label %exit, label %loop

loop:
  %p = phi ptr [ %first, %entry ], [ %np, %body ]
  %acc = phi i64 [ 0, %entry ], [ %f8, %body ]
  %kp = getelementptr inbounds i8, ptr %p, i64 16
  %k = load i64, ptr %kp, align 8
  %hit = icmp eq i64 %k, %key
  br i1 %hit, label %exit, label %body

body:
  %nextp = getelementptr inbounds i8, ptr %p, i64 8
  %n = load atomic i64, ptr %nextp acquire, align 8, !dbg !8
  %np = inttoptr i64 %n to ptr
  %f1 = mul i64 %k, 3
  %f2 = add i64 %f1, %acc
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %more = icmp ne ptr %np, null
  br i1 %more, label %loop, label %exit

exit:
  %r = phi i64 [ 0, %entry ], [ %k, %loop ], [ %f8, %body ]
  ret i64 %r
}

; CHECK-LABEL: define i64 @unguarded
; CHECK: loop:
; CHECK: %chain.proj = getelementptr inbounds i8, ptr %p, i64 8
; CHECK-NEXT: call void @llvm.aarch64.sve.setffr()
; CHECK: call <vscale x 2 x i64> @llvm.aarch64.sve.ldnf1.nxv2i64(
; CHECK: %chain.seed = inttoptr i64 %chain.copy to ptr
; CHECK-NEXT: %chain.proj1 = getelementptr inbounds i8, ptr %chain.seed, i64 8
; CHECK-NEXT: call void @llvm.prefetch.p0(ptr %chain.proj1, i32 0, i32 1, i32 1)
define i64 @unguarded(ptr noundef %head, i64 %key, i64 %limit) #1 !dbg !5 {
entry:
  %h = load atomic i64, ptr %head acquire, align 8
  %first = inttoptr i64 %h to ptr
  %empty = icmp eq ptr %first, null
  br i1 %empty, label %exit, label %loop

loop:
  %p = phi ptr [ %first, %entry ], [ %np, %body ]
  %acc = phi i64 [ 0, %entry ], [ %f8, %body ]
  %kp = getelementptr inbounds i8, ptr %p, i64 16
  %k = load i64, ptr %kp, align 8
  %hit = icmp eq i64 %k, %key
  br i1 %hit, label %exit, label %body

body:
  %nextp = getelementptr inbounds i8, ptr %p, i64 8
  %n = load atomic i64, ptr %nextp acquire, align 8, !dbg !9
  %np = inttoptr i64 %n to ptr
  %f1 = mul i64 %k, 3
  %f2 = add i64 %f1, %acc
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %more = icmp ult i64 %f8, %limit
  br i1 %more, label %loop, label %exit

exit:
  %r = phi i64 [ 0, %entry ], [ %k, %loop ], [ %f8, %body ]
  ret i64 %r
}

attributes #0 = { "target-features"="+neon" }
attributes #1 = { "target-features"="+sve" }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1)
!1 = !DIFile(filename: "rcu.c", directory: "/")
!2 = !{i32 2, !"Debug Info Version", i32 3}
!3 = !{i32 8, !"Dwarf Version", i32 5}
!4 = distinct !DISubprogram(name: "guarded", scope: !1, file: !1, line: 1, unit: !0)
!5 = distinct !DISubprogram(name: "unguarded", scope: !1, file: !1, line: 20, unit: !0)
!8 = !DILocation(line: 7, column: 9, scope: !4)
!9 = !DILocation(line: 26, column: 9, scope: !5)
