; Looking a load up in the load profile must not depend on the execution
; profile.
;
; An inlined load used to be reached by FunctionSamples::findFunctionSamples,
; which keys every call site on FunctionSamples::ProfileIsProbeBased -- a
; process-wide flag set by whichever sample profile was read last. A
; probe-based (CSSPGO) execution profile sets it; the load profile has no
; function-metadata section, so reading it does not set it back. The walk
; then looked up probe ids in a line-keyed profile, arrived nowhere, and the
; leaf-function lookup behind it used the raw linkage name, which the profile
; does not hold in this form. The load went unannotated.
;
; Load entries live on top-level samples only, so the walk never found more
; than the function the load is written in; that function is now asked
; directly, with the name canonicalised by the load profile's own flags.
; The line-based execution profile is the control: the same pipeline with it
; annotated the load before the change too.

; RUN: rm -rf %t && split-file %s %t
; RUN: llvm-profdata merge --sample --extbinary %t/line.prof -o %t/line.afdo
; RUN: llvm-profdata merge --sample --extbinary %t/probe.prof -o %t/probe.afdo
; RUN: llvm-create-load-profile --output=%t/load.afdo \
; RUN:     --function=probe:0:400:10000 --callsite=scan:2:1:probe
; RUN: opt -passes=universal-prefetch-annotate -prefetch-profile-file=%t/load.afdo \
; RUN:     -S %t/scan.ll | FileCheck %s
; RUN: opt -passes='sample-profile,universal-prefetch-annotate' \
; RUN:     -sample-profile-file=%t/line.afdo -prefetch-profile-file=%t/load.afdo \
; RUN:     -S %t/scan.ll | FileCheck %s
; RUN: opt -passes='sample-profile,universal-prefetch-annotate' \
; RUN:     -sample-profile-file=%t/probe.afdo -prefetch-profile-file=%t/load.afdo \
; RUN:     -S %t/scan.ll | FileCheck %s

; CHECK: %v = load i64, ptr %gep, align 8, !dbg !{{[0-9]+}}, !load_prof

;--- line.prof
other:100:10
 1: 10
;--- probe.prof
other:100:10
 1: 10
 !CFGChecksum: 4294967295
;--- scan.ll
target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; @scan at line 20 calls @probe at line 22; the load is line 10 of @probe,
; which starts at line 10. The call site's discriminator 2 has base
; discriminator 1, which is what the profile recorded.
define i64 @scan(ptr %a, i64 %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !9
  %v = load i64, ptr %gep, align 8, !dbg !9
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
; Present so that sample-profile accepts a probe-based profile for the module.
!llvm.pseudo_probe_desc = !{!12}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly)
!1 = !DIFile(filename: "scan.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "scan", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{null}
!8 = distinct !DISubprogram(name: "probe", linkageName: "probe.__uniq.1", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!9 = !DILocation(line: 10, column: 12, scope: !8, inlinedAt: !10)
!10 = !DILocation(line: 22, column: 3, scope: !11)
!11 = !DILexicalBlockFile(scope: !4, file: !1, discriminator: 2)
!12 = !{i64 -2012135647395072713, i64 4294967295, !"other"}
