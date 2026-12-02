; The fallback rests on the backedge-taken count, and a loop whose exit is
; decided by a value read from memory has none. The slice IV is %i, which the
; latch does not test either -- the latch tests a loaded byte -- so neither
; route answers and the candidate is refused, exactly as it was before the
; fallback existed. A cloned index load with nothing to bound it may not run.

; RUN: llvm-create-load-profile --output=%t.afdo --function=scan_until:4:400:10000
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-use-ring-buffer=false \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @scan_until(ptr noundef %a, ptr noundef %b, ptr noundef %stop) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %q = phi ptr [ %stop, %entry ], [ %q.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %i
  %idx = load i32, ptr %a.gep, align 4, !dbg !8
  %ext = sext i32 %idx to i64, !dbg !9
  %bg = getelementptr inbounds i32, ptr %b, i64 %ext, !dbg !9
  %val = load i32, ptr %bg, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  %i.next = add nuw nsw i64 %i, 1
  %q.next = getelementptr inbounds i8, ptr %q, i64 1
  %c = load i8, ptr %q, align 1
  %ec = icmp ne i8 %c, 0
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @scan_until
; CHECK-NOT:   call void @llvm.prefetch
; CHECK-NOT:   safe_iv

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "scan-until.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "scan_until", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
