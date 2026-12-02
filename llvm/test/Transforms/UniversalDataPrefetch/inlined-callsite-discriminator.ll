; A load that was inlined is keyed on its position inside the function it was
; written in, and is looked up there, under that function's name; the call
; sites that inlined it take no part in the key.
;
; -fdebug-info-for-profiling -- which AutoFDO requires -- runs AddDiscriminators,
; and it gives call sites discriminators. A profile that recorded the call site
; without one (0 here, base discriminator 1 in the IR) names a different call
; site. When the lookup walked the inline stack from the caller down, keyed on
; each call site, that walk stopped at the caller, the load's own key was
; looked up in the caller's samples, where it means a different line, and the
; pass did nothing at all. Looked up in the function it is written in, the
; load is found whatever the call site's discriminator.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=probe:0:400:10000 --callsite=scan:2:0:probe
; RUN: opt -mtriple=aarch64-unknown-linux-gnu -mcpu=hip09 \
; RUN:     -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; @scan at line 20 calls @probe at line 22; the load is line 10 of @probe,
; which starts at line 10. The call site carries discriminator 2, whose base
; discriminator is 1, and the profile recorded the call site at 0.
define i64 @scan(ptr noundef %a, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !9
  %v = load i64, ptr %gep, align 8, !dbg !9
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

; CHECK-LABEL: define i64 @scan
; CHECK: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "scan.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "scan", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!9 = !DILocation(line: 10, column: 12, scope: !8, inlinedAt: !10)
!10 = !DILocation(line: 22, column: 3, scope: !11)
!11 = !DILexicalBlockFile(scope: !4, file: !1, discriminator: 2)
