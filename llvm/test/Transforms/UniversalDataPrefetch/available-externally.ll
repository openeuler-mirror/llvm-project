; ThinLTO imports a definition into every module that calls it, and each import
; is compiled by the backend in turn -- so this pass, which runs there, sees the
; same function once per importing module. Code generation keeps none of those
; copies: the module that owns the definition emits it. A prefetch put into one
; reaches no binary, and the work of finding it is spent for nothing.
;
; Measured on a service built with ThinLTO, that was most of the pass's output:
; 1990 prefetches inserted across the build, 15 more prfm in the linked binary.
; folly's SemiFuture<Unit> destructor was processed six times and got 15
; prefetches over four of those copies, none of which survived.
;
; Where the callee is not inlined away, the caller's own run of this pass is
; what clones the address out of it, so nothing is lost by leaving the imported
; copy alone.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=imported:3:400:100000 \
; RUN:     --function=owned:3:400:100000
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define available_externally i64 @imported(ptr noundef %idx, ptr noundef %vals, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %add, %loop ]
  %igep = getelementptr inbounds i64, ptr %idx, i64 %i, !dbg !8
  %j = load i64, ptr %igep, align 8, !dbg !8
  %vgep = getelementptr inbounds i64, ptr %vals, i64 %j, !dbg !9
  %v = load i64, ptr %vgep, align 8, !dbg !9
  %add = add nsw i64 %acc, %v
  %inc = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %inc, %n
  br i1 %ec, label %loop, label %exit

exit:
  %res = phi i64 [ 0, %entry ], [ %add, %loop ]
  ret i64 %res
}

; The same loop in a function this module owns, to show the profile and the
; shape are what they need to be for a prefetch.
define i64 @owned(ptr noundef %idx, ptr noundef %vals, i64 noundef %n) !dbg !14 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %add, %loop ]
  %igep = getelementptr inbounds i64, ptr %idx, i64 %i, !dbg !15
  %j = load i64, ptr %igep, align 8, !dbg !15
  %vgep = getelementptr inbounds i64, ptr %vals, i64 %j, !dbg !16
  %v = load i64, ptr %vgep, align 8, !dbg !16
  %add = add nsw i64 %acc, %v
  %inc = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %inc, %n
  br i1 %ec, label %loop, label %exit

exit:
  %res = phi i64 [ 0, %entry ], [ %add, %loop ]
  ret i64 %res
}

; CHECK-LABEL: define available_externally i64 @imported
; CHECK-NOT: call void @llvm.prefetch

; CHECK-LABEL: define i64 @owned
; CHECK: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "imported.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "imported", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
!14 = distinct !DISubprogram(name: "owned", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!15 = !DILocation(line: 22, column: 12, scope: !14)
!16 = !DILocation(line: 23, column: 12, scope: !14)
