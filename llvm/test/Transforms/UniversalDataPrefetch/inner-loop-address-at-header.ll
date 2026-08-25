; A load's address can be an affine recurrence of a loop other than the one the
; load runs in. An inner loop that scans forward leaves its induction variable
; behind it, and the outer loop's body reads at the position the scan stopped
; at: the address is {a,+,4} of the *inner* loop, read from a block that the
; inner loop has already exited.
;
; Being an affine recurrence was taken as licence to expand it at the top of
; the loop the prefetch is issued from. SCEV names a value by the instruction
; that computes it and says nothing about where that instruction stands, and
; this one stands inside the inner loop, which the outer header does not
; dominate. Expanding it there produced a use of a definition that comes later
; and the verifier rejected the function.
;
; The address is asked whether it is available at the header before it is
; expanded, and the candidate falls back to cloning the address slice, which
; here declines it -- the scan's induction variable is not the loop's own and
; is not an arm merge either. Nothing is prefetched, and the function is left
; as it was.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=scan:2:200:100000:250:4 \
; RUN:     --function=direct:2:200:100000:250:4
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define void @scan(ptr noalias noundef %a, ptr noalias noundef %r,
                  i64 noundef %n, i64 noundef %m) !dbg !4 {
entry:
  br label %outer

outer:
  %i = phi i64 [ 0, %entry ], [ %i.next, %outer.latch ]
  br label %inner

; The scan. What it leaves behind is an induction variable of this loop.
inner:
  %j = phi i64 [ 0, %outer ], [ %j.next, %inner ]
  %j.next = add nuw nsw i64 %j, 1
  %jc = icmp ult i64 %j.next, %m
  br i1 %jc, label %inner, label %after

; Reached with the scan finished; %j.next is {1,+,1} of %inner, and %inner is
; behind us.
after:
  %gep = getelementptr inbounds i32, ptr %a, i64 %j.next, !dbg !8
  %val = load i32, ptr %gep, align 4, !dbg !8
  %f1 = mul i32 %val, 3
  %f2 = add i32 %f1, 7
  %f3 = mul i32 %f2, 3
  %f4 = add i32 %f3, 7
  %f5 = mul i32 %f4, 3
  %f6 = add i32 %f5, 7
  %f7 = mul i32 %f6, 3
  %f8 = add i32 %f7, 7
  %r.gep = getelementptr inbounds i32, ptr %r, i64 %i
  store i32 %f8, ptr %r.gep, align 4
  br label %outer.latch

outer.latch:
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp ult i64 %i.next, %n
  br i1 %ec, label %outer, label %exit

exit:
  ret void
}

; No prefetch, and -- what the verifier had been failing on -- no address
; expanded at the header out of the scan's induction variable.
; CHECK-LABEL: define void @scan
; CHECK-NOT:   call void @llvm.prefetch

; The same array read at the enclosing loop's own induction variable. The
; address is an affine recurrence of the loop the prefetch is issued from, the
; header has everything it names, and it is prefetched as before -- the check
; above turns away the address it cannot place, not every address.
define void @direct(ptr noalias noundef %a, ptr noalias noundef %r,
                    i64 noundef %n) !dbg !14 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %gep = getelementptr inbounds i32, ptr %a, i64 %i, !dbg !18
  %val = load i32, ptr %gep, align 4, !dbg !18
  %f1 = mul i32 %val, 3
  %f2 = add i32 %f1, 7
  %f3 = mul i32 %f2, 3
  %f4 = add i32 %f3, 7
  %f5 = mul i32 %f4, 3
  %f6 = add i32 %f5, 7
  %f7 = mul i32 %f6, 3
  %f8 = add i32 %f7, 7
  %r.gep = getelementptr inbounds i32, ptr %r, i64 %i
  store i32 %f8, ptr %r.gep, align 4
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp ult i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret void
}

; CHECK-LABEL: define void @direct
; CHECK:       call void @llvm.prefetch.p0

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "scan.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "scan", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!14 = distinct !DISubprogram(name: "direct", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!18 = !DILocation(line: 22, column: 12, scope: !14)
