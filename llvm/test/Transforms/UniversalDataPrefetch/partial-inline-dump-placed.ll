; A successful Layer 2 partial-inline prefetch reported nothing. The Layer 2
; arm of the candidate loop charged the budget, set Changed and fell straight to
; `continue`; only its failure branch called reportRejection. So every
; cross-function placement was invisible to -prefetch-verbose-dump, while the
; prfm it emitted was of course still in the binary.
;
; The census that exposed it: 502.gcc_r reported 94 placements against 253
; linked prfm, and 523.xalancbmk_r 63 against 111. Counting the candidates that
; left the loop through no reporting path at all -- 141 and 43 -- closes both
; ratios to the same 1.05 prfm per placement.
;
; The same loop as partial-inline-pointer-arg.ll, which pins the code that is
; generated. This pins that the dump says so.

; RUN: llvm-create-load-profile --output=%t.afdo --function=get:1:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=100 \
; RUN:     -prefetch-verbose-dump -disable-output < %s 2>&1 | FileCheck %s

; The candidate is seen, and -- this is the part that regressed -- it is also
; reported as placed, in the caller, with the loop it went into named.
; CHECK: [Prefetch] candidate
; CHECK: [Prefetch] placed in sum for
; CHECK-SAME: loop=
; Nothing may claim it was refused as well.
; CHECK-NOT: [Prefetch] rejected

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @get(ptr noundef %base) noinline !dbg !10 {
entry:
  %gep = getelementptr inbounds i32, ptr %base, i64 3, !dbg !12
  %v = load i32, ptr %gep, align 4, !dbg !12
  ret i32 %v
}

define i32 @sum(ptr noundef %arr, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %arg = getelementptr inbounds i32, ptr %arr, i64 %i, !dbg !8
  %v = call i32 @get(ptr %arg), !dbg !8
  %add = add nsw i32 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "callee.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "sum", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "get", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 2, column: 12, scope: !10)
