; When a hash table's mask lives behind a pointer chase -- this->rep_->mask --
; the address slice for the delinquent load contains two loads: one that reads
; the rep_ pointer, and one that reads the mask through it. Both are
; loop-invariant (the parameter `this` does not change between iterations), so
; cloning them to an advanced IV reads the same values the originals would.
;
; The second-level indirection check does not recognise that safety. It sees
; that the mask load's address came out of the rep_ load and rejects it, even
; though the address was determined entirely by `this`, not by anything the
; loop's induction variable touched. The prefetch the candidate needs is never
; emitted.
;
; The check has to distinguish loads whose addresses are loop-invariant (not
; derived from any other load's result) from loads whose addresses are truly
; second-level (derived from a load that itself depends on the IV). Only the
; latter are unsafe to clone.

; RUN: llvm-create-load-profile --output=%t.afdo --function=probe:4:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=100 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

%struct.item = type { i64, i64 }

; probe(this, table, hv):
;   rep  = this->rep_        ; offset 0 from this
;   mask = rep->mask         ; offset 8 from rep
;   idx  = hv & mask
;   return table[idx].fid
define i64 @probe(ptr noundef %this, ptr noundef %table, i64 noundef %hv) noinline !dbg !10 {
entry:
  %rep_gep = getelementptr inbounds i8, ptr %this, i64 0, !dbg !11
  %rep = load ptr, ptr %rep_gep, align 8, !dbg !11
  %mask_gep = getelementptr inbounds i8, ptr %rep, i64 8, !dbg !12
  %mask = load i32, ptr %mask_gep, align 4, !dbg !12
  %hv_trunc = trunc i64 %hv to i32, !dbg !13
  %masked = and i32 %hv_trunc, %mask, !dbg !13
  %idx = zext i32 %masked to i64, !dbg !13
  %addr = getelementptr inbounds %struct.item, ptr %table, i64 %idx, !dbg !14
  %result = load i64, ptr %addr, align 8, !dbg !14
  ret i64 %result
}

define i64 @query(ptr noundef %this, ptr noundef %table, ptr noundef %keys, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %kgep = getelementptr inbounds i64, ptr %keys, i64 %i
  %hv = load i64, ptr %kgep, align 8
  %v = call i64 @probe(ptr %this, ptr %table, i64 %hv), !dbg !8
  %add = add nsw i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i64 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i64 %res
}

; CHECK-LABEL: define i64 @query
; CHECK: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "callee.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "query", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 2, column: 12, scope: !10)
!12 = !DILocation(line: 3, column: 12, scope: !10)
!13 = !DILocation(line: 4, column: 12, scope: !10)
!14 = !DILocation(line: 5, column: 12, scope: !10)
