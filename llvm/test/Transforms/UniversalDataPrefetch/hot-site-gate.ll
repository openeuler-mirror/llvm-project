; The load profile says a load is slow; it does not say where the program spends
; its time reaching it. Layers 2 and 3 copy one profile entry onto every call
; site of the callee, and an inlined copy of a load inherits the summed entry of
; every other copy, so a few loads become hundreds of placements on paths that
; hardly ever run. @callee below has one load and one profile entry, and only
; the execution count at each site says which of its callers deserves a
; prefetch.

; RUN: llvm-create-load-profile --output=%t.afdo --function=callee:3:400:10000 \
; RUN:     --function=hot_loop:3:400:10000 --function=cold_loop:3:400:10000 \
; RUN:     --function=cold_loop_hot_call:4:400:10000
; RUN: opt -passes='require<profile-summary>,universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-call-chain-min-insns=30 -S < %s | FileCheck %s
;
; A lower bar: the 99.9999th percentile sits at count 1, so @cold_caller's five
; entries clear it. What is compared is the percentile asked for, not a fixed
; idea of hot.
; RUN: opt -passes='require<profile-summary>,universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-call-chain-min-insns=30 -prefetch-hot-site-percentile=999999 \
; RUN:     -S < %s | FileCheck %s --check-prefix=LOW
;
; What a real build runs is the legacy pipeline, through llc.
; RUN: llc -enable-universal-prefetcher \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-call-chain-min-insns=30 \
; RUN:     -stop-after=universal-data-prefetch -o - %s | FileCheck %s
;
; These sites leave no `rejected` line, never having become candidates, so the
; dump counts them.
; RUN: opt -passes='require<profile-summary>,universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-call-chain-min-insns=30 -prefetch-verbose-dump \
; RUN:     -disable-output %s 2>&1 | FileCheck %s --check-prefix=DUMP
; DUMP-NOT: cold sites in hot_caller
; DUMP: [Prefetch] cold sites in cold_caller: 1 (percentile 990000)
;
; Off, every site is back.
; RUN: opt -passes='require<profile-summary>,universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-call-chain-min-insns=30 -prefetch-hot-site-percentile=0 \
; RUN:     -S < %s | FileCheck %s --check-prefix=ALL
;
; With no summary in the module, there is nothing to rank a count against, and a
; build without an execution profile must not lose its prefetches for that.
; RUN: sed 's/!{!2, !3, !30}/!{!2, !3}/' %s | \
; RUN:   opt -passes='require<profile-summary>,universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-call-chain-min-insns=30 -S | FileCheck %s --check-prefix=ALL
;
; Nor where no pipeline computed the summary at all.
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-call-chain-min-insns=30 -S < %s | FileCheck %s --check-prefix=ALL

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; Thirty instructions ahead of the load, so that a prefetch before the call has
; the lead Layer 3 asks for.
define i64 @callee(ptr noundef %b, i64 noundef %idx) noinline !dbg !10 !prof !20 {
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
  %off = shl nsw i64 %idx, 6, !dbg !12
  %gep = getelementptr inbounds i64, ptr %b, i64 %off, !dbg !12
  %v = load i64, ptr %gep, align 8, !dbg !12
  %s = add i64 %v, %f30
  ret i64 %s
}

; Layer 3, a hundred thousand entries: above the threshold of 10000.
define i64 @hot_caller(ptr noundef %b, i64 noundef %idx) !dbg !13 !prof !20 {
entry:
  %r = call i64 @callee(ptr %b, i64 %idx), !dbg !14
  ret i64 %r
}

; CHECK-LABEL: define i64 @hot_caller
; CHECK: call void @llvm.prefetch
; LOW-LABEL: define i64 @hot_caller
; LOW: call void @llvm.prefetch
; ALL-LABEL: define i64 @hot_caller
; ALL: call void @llvm.prefetch

; Layer 3, five entries: the same call to the same load.
define i64 @cold_caller(ptr noundef %b, i64 noundef %idx) !dbg !15 !prof !21 {
entry:
  %r = call i64 @callee(ptr %b, i64 %idx), !dbg !16
  ret i64 %r
}

; CHECK-LABEL: define i64 @cold_caller
; CHECK-NOT: call void @llvm.prefetch
; LOW-LABEL: define i64 @cold_caller
; LOW: call void @llvm.prefetch
; ALL-LABEL: define i64 @cold_caller
; ALL: call void @llvm.prefetch

; The function is hot; the arm holding the call is not. The count is the block's
; and not the function's.
define i64 @cold_arm_caller(ptr noundef %b, i64 noundef %idx, i1 noundef %c) !dbg !17 !prof !20 {
entry:
  br i1 %c, label %rare, label %out, !prof !22

rare:
  %r = call i64 @callee(ptr %b, i64 %idx), !dbg !18
  br label %out

out:
  %p = phi i64 [ 0, %entry ], [ %r, %rare ]
  ret i64 %p
}

; CHECK-LABEL: define i64 @cold_arm_caller
; CHECK-NOT: call void @llvm.prefetch
; ALL-LABEL: define i64 @cold_arm_caller
; ALL: call void @llvm.prefetch

; No sample ever landed here. The module has a summary, so a function without a
; count is one the profile saw no time in; it is not an unknown to be given the
; benefit of the doubt.
define i64 @unprofiled_caller(ptr noundef %b, i64 noundef %idx) !dbg !19 !prof !23 {
entry:
  %r = call i64 @callee(ptr %b, i64 %idx), !dbg !24
  ret i64 %r
}

; CHECK-LABEL: define i64 @unprofiled_caller
; CHECK-NOT: call void @llvm.prefetch
; ALL-LABEL: define i64 @unprofiled_caller
; ALL: call void @llvm.prefetch

; Layer 1: the load's own block is what is counted. A hundred entries of about
; a thousand iterations each.
define i64 @hot_loop(ptr noundef %a, i64 noundef %n) !dbg !25 !prof !26 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !27
  %v = load i64, ptr %gep, align 8, !dbg !27
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit, !prof !28

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @hot_loop
; CHECK: call void @llvm.prefetch
; ALL-LABEL: define i64 @hot_loop
; ALL: call void @llvm.prefetch

; The same loop entered once: about a thousand runs of the load.
define i64 @cold_loop(ptr noundef %a, i64 noundef %n) !dbg !29 !prof !40 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !41
  %v = load i64, ptr %gep, align 8, !dbg !41
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit, !prof !28

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @cold_loop
; CHECK-NOT: call void @llvm.prefetch
; ALL-LABEL: define i64 @cold_loop
; ALL: call void @llvm.prefetch

; Layer 2: a hundred entries of about a thousand calls each.
define i64 @hot_call_in_loop(ptr noundef %b, i64 noundef %n) !dbg !42 !prof !26 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %r = call i64 @callee(ptr %b, i64 %i), !dbg !43
  %acc.next = add i64 %acc, %r
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit, !prof !28

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @hot_call_in_loop
; CHECK: call void @llvm.prefetch
; ALL-LABEL: define i64 @hot_call_in_loop
; ALL: call void @llvm.prefetch

; The same loop entered once.
define i64 @cold_call_in_loop(ptr noundef %b, i64 noundef %n) !dbg !44 !prof !40 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %r = call i64 @callee(ptr %b, i64 %i), !dbg !45
  %acc.next = add i64 %acc, %r
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit, !prof !28

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @cold_call_in_loop
; CHECK-NOT: call void @llvm.prefetch
; ALL-LABEL: define i64 @cold_call_in_loop
; ALL: call void @llvm.prefetch

; Layer 3 is for a function the first two layers found nothing in. This one has
; a loop load they did find, in a loop too cold to keep, and turning it down must
; not read as there having been nothing to find: the gate only removes
; placements, so the census before and after it can be compared site by site.
define i64 @cold_loop_hot_call(ptr noundef %a, i64 noundef %n, i1 noundef %c) !dbg !46 !prof !20 {
entry:
  br i1 %c, label %loop, label %after, !prof !22

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !47
  %v = load i64, ptr %gep, align 8, !dbg !47
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %after, !prof !28

after:
  %p = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %r = call i64 @callee(ptr %a, i64 %p), !dbg !48
  ret i64 %r
}

; CHECK-LABEL: define i64 @cold_loop_hot_call
; CHECK-NOT: call void @llvm.prefetch
; CHECK-LABEL: declare

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3, !30}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "site.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!10 = distinct !DISubprogram(name: "callee", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 4, column: 12, scope: !10)
!13 = distinct !DISubprogram(name: "hot_caller", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!14 = !DILocation(line: 11, column: 12, scope: !13)
!15 = distinct !DISubprogram(name: "cold_caller", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!16 = !DILocation(line: 21, column: 12, scope: !15)
!17 = distinct !DISubprogram(name: "cold_arm_caller", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!18 = !DILocation(line: 31, column: 12, scope: !17)
!19 = distinct !DISubprogram(name: "unprofiled_caller", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!20 = !{!"function_entry_count", i64 100000}
!21 = !{!"function_entry_count", i64 5}
!22 = !{!"branch_weights", i32 1, i32 99999}
!23 = !{!"function_entry_count", i64 -1}
!24 = !DILocation(line: 41, column: 12, scope: !19)
!25 = distinct !DISubprogram(name: "hot_loop", scope: !1, file: !1, line: 50, type: !5, scopeLine: 50, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!26 = !{!"function_entry_count", i64 100}
!27 = !DILocation(line: 53, column: 12, scope: !25)
!28 = !{!"branch_weights", i32 1023, i32 1}
!29 = distinct !DISubprogram(name: "cold_loop", scope: !1, file: !1, line: 60, type: !5, scopeLine: 60, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!30 = !{i32 1, !"ProfileSummary", !31}
!31 = !{!32, !33, !34, !35, !36, !37, !38, !39}
!32 = !{!"ProfileFormat", !"SampleProfile"}
!33 = !{!"TotalCount", i64 1000000}
!34 = !{!"MaxCount", i64 100000}
!35 = !{!"MaxInternalCount", i64 100000}
!36 = !{!"MaxFunctionCount", i64 100000}
!37 = !{!"NumCounts", i64 10}
!38 = !{!"NumFunctions", i64 5}
!39 = !{!"DetailedSummary", !49}
!40 = !{!"function_entry_count", i64 1}
!41 = !DILocation(line: 63, column: 12, scope: !29)
!42 = distinct !DISubprogram(name: "hot_call_in_loop", scope: !1, file: !1, line: 70, type: !5, scopeLine: 70, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!43 = !DILocation(line: 71, column: 12, scope: !42)
!44 = distinct !DISubprogram(name: "cold_call_in_loop", scope: !1, file: !1, line: 80, type: !5, scopeLine: 80, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!45 = !DILocation(line: 81, column: 12, scope: !44)
!46 = distinct !DISubprogram(name: "cold_loop_hot_call", scope: !1, file: !1, line: 90, type: !5, scopeLine: 90, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!47 = !DILocation(line: 94, column: 12, scope: !46)
!48 = !DILocation(line: 95, column: 12, scope: !46)
!49 = !{!50, !51}
!50 = !{i32 990000, i64 10000, i32 5}
!51 = !{i32 999999, i64 1, i32 9}
