; An atomic load is not a volatile one: it carries no refusal of being read
; twice, and the chain direction's copies take an atomic load's ordering with
; them. But admitting one to the non-faulting read changes what the default-on
; paths emit -- the indirect path here, the callee slice elsewhere -- for
; programs that never asked for the chain direction. So outside the chain
; direction an atomic load keeps the treatment it always had: the
; non-faulting read does not stand in for it, and with nothing else to make
; the early read safe the candidate is given up.
;
; non-faulting-pointer-load.ll is the same function with a plain load, where
; the ldnf1 copy is placed.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=chase:5:400:10000
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=1 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"

define i32 @chase(ptr noundef %a, ptr noundef %tbl, i64 noundef %n) #0 !dbg !4 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %iv, !dbg !8
  %i1 = load i64, ptr %a.gep, align 8, !dbg !8
  %t.gep = getelementptr inbounds ptr, ptr %tbl, i64 %i1, !dbg !9
  %p = load atomic ptr, ptr %t.gep monotonic, align 8, !dbg !9
  %val = load i32, ptr %p, align 4, !dbg !10
  %add = add nsw i32 %sum, %val, !dbg !10
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @chase(
; CHECK-NOT: @llvm.aarch64.sve.ldnf1
; CHECK-NOT: call void @llvm.prefetch.p0(
; CHECK: ret i32

attributes #0 = { "target-features"="+sve" }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "chase.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "chase", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
!10 = !DILocation(line: 6, column: 12, scope: !4)
