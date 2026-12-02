; The iteration-time estimate and the slice cost ask the target what each
; instruction costs, and the target answers in machine value types. A value IR
; lets a load produce as a first-class aggregate -- the { i64, i64 } pair read
; here -- has none, and asking about it does not fail the question, it aborts
; the type legalization under it and takes the compiler down.
;
; Such an instruction is left out of both sums instead. The pair load is also in
; the address slice of the profiled load, which is still prefetched: one
; instruction more or less does not move the distance the estimate feeds.

; RUN: llvm-create-load-profile --output=%t.afdo --function=pair_walk:4:400:10000
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-use-ring-buffer=false \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; CHECK-LABEL: define i64 @pair_walk
; CHECK:       load { i64, i64 }, ptr %{{.*}}
; CHECK:       call void @llvm.prefetch
define i64 @pair_walk(ptr noundef %pairs, ptr noundef %b, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %sum = phi i64 [ 0, %entry ], [ %add, %loop ]
  %p.gep = getelementptr inbounds { i64, i64 }, ptr %pairs, i64 %i
  %pair = load { i64, i64 }, ptr %p.gep, align 8, !dbg !8
  %k = extractvalue { i64, i64 } %pair, 0, !dbg !8
  %bg = getelementptr inbounds i64, ptr %b, i64 %k, !dbg !9
  %val = load i64, ptr %bg, align 8, !dbg !9
  %add = add nsw i64 %sum, %val, !dbg !9
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp ult i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %add
}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "pair-walk.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "pair_walk", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
