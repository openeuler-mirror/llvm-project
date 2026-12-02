; Direction A issues its prefetch immediately before the call, so what stands
; between the prefetch and the load is what the callee does on its way there.
; The gate that decides whether that is enough time measured it as the
; instructions ahead of the call in the caller plus the callee's whole static
; size, and neither is that:
;
;   - the instructions ahead of the call have already run when the prefetch is
;     issued, so they buy no lead at all;
;   - the callee's size counts every arm of every branch, including the ones
;     reached only when the load is not.
;
; @early below is the shape this turns away: fifty-one instructions of callee,
; of which two run before the delinquent load in its entry block. @late has the
; same fifty-odd instructions arranged so they must run first, and is admitted
; either way.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=early:3:400:10000 --function=late:3:400:10000
; The honest count is what runs by default now.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-call-chain-min-insns=30 \
; RUN:     -S < %s | FileCheck %s --check-prefix=HONEST
;
; Taken away, the old count credits the prefetch with instructions that ran
; before it was issued and with arms of the callee the load is not on.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-call-chain-min-insns=30 \
; RUN:     -prefetch-call-chain-honest-lead=false \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; Fifty-one instructions, of which two precede the load. The forty-four adds
; are in a block the load's block does not reach through.
define i64 @early(ptr noundef %b, i64 noundef %idx, i1 noundef %c) noinline !dbg !10 {
entry:
  %off = shl nsw i64 %idx, 6, !dbg !12
  %gep = getelementptr inbounds i64, ptr %b, i64 %off, !dbg !12
  %v = load i64, ptr %gep, align 8, !dbg !12
  br i1 %c, label %tail, label %out

tail:
  %t1 = add i64 %v, 1
  %t2 = add i64 %t1, 1
  %t3 = add i64 %t2, 1
  %t4 = add i64 %t3, 1
  %t5 = add i64 %t4, 1
  %t6 = add i64 %t5, 1
  %t7 = add i64 %t6, 1
  %t8 = add i64 %t7, 1
  %t9 = add i64 %t8, 1
  %t10 = add i64 %t9, 1
  %t11 = add i64 %t10, 1
  %t12 = add i64 %t11, 1
  %t13 = add i64 %t12, 1
  %t14 = add i64 %t13, 1
  %t15 = add i64 %t14, 1
  %t16 = add i64 %t15, 1
  %t17 = add i64 %t16, 1
  %t18 = add i64 %t17, 1
  %t19 = add i64 %t18, 1
  %t20 = add i64 %t19, 1
  %t21 = add i64 %t20, 1
  %t22 = add i64 %t21, 1
  %t23 = add i64 %t22, 1
  %t24 = add i64 %t23, 1
  %t25 = add i64 %t24, 1
  %t26 = add i64 %t25, 1
  %t27 = add i64 %t26, 1
  %t28 = add i64 %t27, 1
  %t29 = add i64 %t28, 1
  %t30 = add i64 %t29, 1
  %t31 = add i64 %t30, 1
  %t32 = add i64 %t31, 1
  %t33 = add i64 %t32, 1
  %t34 = add i64 %t33, 1
  %t35 = add i64 %t34, 1
  %t36 = add i64 %t35, 1
  %t37 = add i64 %t36, 1
  %t38 = add i64 %t37, 1
  %t39 = add i64 %t38, 1
  %t40 = add i64 %t39, 1
  %t41 = add i64 %t40, 1
  %t42 = add i64 %t41, 1
  %t43 = add i64 %t42, 1
  %t44 = add i64 %t43, 1
  br label %out

out:
  %r = phi i64 [ %v, %entry ], [ %t44, %tail ]
  ret i64 %r
}

define i64 @call_early(ptr noundef %b, i64 noundef %idx, i1 noundef %c) !dbg !4 {
entry:
  %r = call i64 @early(ptr %b, i64 %idx, i1 %c), !dbg !8
  ret i64 %r
}

; CHECK-LABEL: define i64 @call_early
; CHECK: %[[OFF:.*]] = shl i64 %idx, 6
; CHECK: %[[GEP:.*]] = getelementptr i64, ptr %b, i64 %[[OFF]]
; CHECK: call void @llvm.prefetch.p0(ptr %[[GEP]]

; HONEST-LABEL: define i64 @call_early
; HONEST-NOT: call void @llvm.prefetch

; The same instruction count, in a block the load's block is reached through.
define i64 @late(ptr noundef %b, i64 noundef %idx) noinline !dbg !20 {
entry:
  %f1 = add i64 %idx, 1
  %f2 = add i64 %f1, 1
  %f3 = add i64 %f2, 1
  %f4 = add i64 %f3, 1
  %f5 = add i64 %f4, 1
  %f6 = add i64 %f5, 1
  %f7 = add i64 %f6, 1
  %f8 = add i64 %f7, 1
  %f9 = add i64 %f8, 1
  %f10 = add i64 %f9, 1
  %f11 = add i64 %f10, 1
  %f12 = add i64 %f11, 1
  %f13 = add i64 %f12, 1
  %f14 = add i64 %f13, 1
  %f15 = add i64 %f14, 1
  %f16 = add i64 %f15, 1
  %f17 = add i64 %f16, 1
  %f18 = add i64 %f17, 1
  %f19 = add i64 %f18, 1
  %f20 = add i64 %f19, 1
  %f21 = add i64 %f20, 1
  %f22 = add i64 %f21, 1
  %f23 = add i64 %f22, 1
  %f24 = add i64 %f23, 1
  %f25 = add i64 %f24, 1
  %f26 = add i64 %f25, 1
  %f27 = add i64 %f26, 1
  %f28 = add i64 %f27, 1
  %f29 = add i64 %f28, 1
  %f30 = add i64 %f29, 1
  br label %work

work:
  %off = shl nsw i64 %idx, 6, !dbg !22
  %gep = getelementptr inbounds i64, ptr %b, i64 %off, !dbg !22
  %v = load i64, ptr %gep, align 8, !dbg !22
  %s = add i64 %v, %f30
  ret i64 %s
}

define i64 @call_late(ptr noundef %b, i64 noundef %idx) !dbg !24 {
entry:
  %r = call i64 @late(ptr %b, i64 %idx), !dbg !25
  ret i64 %r
}

; CHECK-LABEL: define i64 @call_late
; CHECK: call void @llvm.prefetch.p0

; HONEST-LABEL: define i64 @call_late
; HONEST: call void @llvm.prefetch.p0

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "lead.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "call_early", scope: !1, file: !1, line: 60, type: !5, scopeLine: 60, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 61, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "early", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 4, column: 12, scope: !10)
!20 = distinct !DISubprogram(name: "late", scope: !1, file: !1, line: 100, type: !5, scopeLine: 100, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!22 = !DILocation(line: 103, column: 12, scope: !20)
!24 = distinct !DISubprogram(name: "call_late", scope: !1, file: !1, line: 160, type: !5, scopeLine: 160, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!25 = !DILocation(line: 161, column: 12, scope: !24)
