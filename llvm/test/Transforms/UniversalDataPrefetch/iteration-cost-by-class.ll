; The distance formula divides the latency by how long an iteration takes, and
; that is estimated by adding up what the body's instructions cost. Counting
; them instead prices a double-precision multiply at what an add costs, which
; they are not: they issue on different ports at different rates, and a body of
; the one takes longer than a body of the other. The target knows the numbers,
; so ask it for the throughput cost of each instruction rather than its size.
;
; The two loops walk the same 512-byte stride with the same load profile and
; carry the same number of instructions. They differ only in whether the eight
; operations between the load and the accumulator are integer or floating point.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=int_body:3:400:10000 \
; RUN:     --function=fp_body:3:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i64 @int_body(ptr noundef %a, i64 noundef %n) !dbg !4 {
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
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; 60 iterations ahead at a 512 byte stride.
; CHECK-LABEL: define i64 @int_body
; CHECK: add i64 %{{.*}}, 30720
; CHECK: call void @llvm.prefetch

; The same loop with the four multiplies and five adds in double precision. On
; this target a scalar floating-point multiply issues at half the rate of an
; integer one, so the same nine operations take longer and fewer of them fit
; into the latency being hidden.
define double @fp_body(ptr noundef %a, i64 noundef %n) !dbg !10 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi double [ 0.0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %a.gep = getelementptr inbounds double, ptr %a, i64 %off, !dbg !11
  %v = load double, ptr %a.gep, align 8, !dbg !11
  %f1 = fmul double %v, 3.0
  %f2 = fadd double %f1, 7.0
  %f3 = fmul double %f2, 3.0
  %f4 = fadd double %f3, 7.0
  %f5 = fmul double %f4, 3.0
  %f6 = fadd double %f5, 7.0
  %f7 = fmul double %f6, 3.0
  %f8 = fadd double %f7, 7.0
  %acc.next = fadd double %acc, %f8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret double %acc.next
}

; 46 iterations ahead at the same stride.
; CHECK-LABEL: define double @fp_body
; CHECK: add i64 %{{.*}}, 23552
; CHECK: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "class.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "int_body", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "fp_body", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 33, column: 12, scope: !10)
