; Two candidates in one function, both of which can only read their table with
; SVE's non-faulting load. Nothing about the second depends on the first, so
; both should be placed.
;
; They were not. canUseNonFaultingLoad refuses when anything in the function
; already touches the first-fault register, and the check did not distinguish
; the sequences this pass emits from anyone else's -- so the first placement's
; own setffr refused the tier to every later candidate in the function. The
; rule that came out was "one non-faulting read per function, first come first
; served", with "first" decided by the candidate ranking rather than by any
; property of the candidates. On 502.gcc_r it refused a chain-slot prefetch at
; ./tree-flow-inline.h:668 that the same source line got in two other inlining
; contexts (spec2017-optimization.md §31.13).
;
; A setffr immediately followed by an ldnf1, with nothing reading the register
; back, cannot disturb another sequence of the same shape. What it would
; disturb -- a first-faulting sequence that reads FFR for its fault record --
; is still refused, and non-faulting-slice-load.ll's @lookup_ffr is the test
; for that half.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=two_tables:5:400:10000 \
; RUN:     --function=two_tables:15:400:10000
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=2 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -S < %s | FileCheck %s
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=2 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -prefetch-use-non-faulting-loads=false \
; RUN:     -S < %s | FileCheck %s --check-prefix=OFF

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"

; Both tables are pointer arguments, so neither address can be clamped inside a
; known object and both clones need the non-faulting read.
define i32 @two_tables(ptr noundef %a, ptr noundef %tbl, ptr noundef %v,
                       ptr noundef %a2, ptr noundef %tbl2, ptr noundef %v2,
                       i64 noundef %n) #0 !dbg !4 {
entry:
  br label %loop1

loop1:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop1 ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop1 ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !8
  %i1 = load i32, ptr %a.gep, align 4, !dbg !8
  %i1.ext = sext i32 %i1 to i64, !dbg !9
  %t.gep = getelementptr inbounds i32, ptr %tbl, i64 %i1.ext, !dbg !9
  %i2 = load i32, ptr %t.gep, align 4, !dbg !9
  %i2.ext = sext i32 %i2 to i64, !dbg !10
  %v.gep = getelementptr inbounds i32, ptr %v, i64 %i2.ext, !dbg !10
  %val = load i32, ptr %v.gep, align 4, !dbg !10
  %add = add nsw i32 %sum, %val, !dbg !10
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop1, label %mid

mid:
  br label %loop2

loop2:
  %jv = phi i64 [ 0, %mid ], [ %jv.next, %loop2 ]
  %sum2 = phi i32 [ %add, %mid ], [ %add2, %loop2 ]
  %a2.gep = getelementptr inbounds i32, ptr %a2, i64 %jv, !dbg !11
  %j1 = load i32, ptr %a2.gep, align 4, !dbg !11
  %j1.ext = sext i32 %j1 to i64, !dbg !12
  %t2.gep = getelementptr inbounds i32, ptr %tbl2, i64 %j1.ext, !dbg !12
  %j2 = load i32, ptr %t2.gep, align 4, !dbg !12
  %j2.ext = sext i32 %j2 to i64, !dbg !13
  %v2.gep = getelementptr inbounds i32, ptr %v2, i64 %j2.ext, !dbg !13
  %val2 = load i32, ptr %v2.gep, align 4, !dbg !13
  %add2 = add nsw i32 %sum2, %val2, !dbg !13
  %jv.next = add nuw nsw i64 %jv, 1
  %ec2 = icmp slt i64 %jv.next, %n
  br i1 %ec2, label %loop2, label %exit

exit:
  ret i32 %add2
}

; CHECK-LABEL: define i32 @two_tables(
; CHECK: call void @llvm.aarch64.sve.setffr()
; CHECK: call <vscale x 4 x i32> @llvm.aarch64.sve.ldnf1.nxv4i32(
; CHECK: call void @llvm.prefetch.p0(
; The second loop's own sequence, which the first one's used to refuse.
; CHECK: call void @llvm.aarch64.sve.setffr()
; CHECK: call <vscale x 4 x i32> @llvm.aarch64.sve.ldnf1.nxv4i32(
; CHECK: call void @llvm.prefetch.p0(

; Without the instruction there is nothing to make either read safe, so both
; candidates are given up as before.
; OFF-LABEL: define i32 @two_tables(
; OFF-NOT: call void @llvm.prefetch.p0(
; OFF-NOT: call void @llvm.aarch64.sve.setffr()

attributes #0 = { "target-features"="+sve" }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "two_tables.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "two_tables", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
!10 = !DILocation(line: 6, column: 12, scope: !4)
!11 = !DILocation(line: 14, column: 12, scope: !4)
!12 = !DILocation(line: 15, column: 12, scope: !4)
!13 = !DILocation(line: 16, column: 12, scope: !4)
