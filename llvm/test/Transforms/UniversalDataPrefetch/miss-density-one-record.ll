; A loop is left alone when it misses on too much of the little work it does,
; because the out-of-order window already holds enough misses to saturate the
; memory system and a prefetch would only compete for the same resources. What
; saturates it is lines requested, so two delinquent loads reading two fields of
; one record are one miss between them, and the density that decides this asks
; whether a pair shares a line before counting them apart.
;
; It asked the target for the size of a line and took no answer for the answer
; "no two addresses ever share one". A target names that size to tune its own
; prefetch pass, and the generic subtarget -- what a compile without -mcpu
; selects -- names nothing. Every field of every record then counted as its own
; miss, roughly doubling the density of exactly the loops the dedup was written
; for, and they were dropped as saturated.
;
; Here two fields eight bytes apart are read from the same record. Counted
; together the loop is under the cap and gets its prefetch; counted apart it is
; over and gets nothing.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=two_fields:2:12:100000 \
; RUN:     --function=two_fields:3:200:100000:250:4 \
; RUN:     --function=two_fields:4:200:100000:250:4
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0.09 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

%struct.Rec = type { i64, i64 }

define void @two_fields(ptr noalias noundef %idx, ptr noalias noundef %recs,
                        ptr noalias noundef %out, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  %idx.gep = getelementptr inbounds i32, ptr %idx, i64 %i, !dbg !8
  %k = load i32, ptr %idx.gep, align 4, !dbg !8
  %kz = zext i32 %k to i64
  %rec = getelementptr inbounds %struct.Rec, ptr %recs, i64 %kz, !dbg !9
  %a = load i64, ptr %rec, align 8, !dbg !9
  %b.p = getelementptr inbounds i8, ptr %rec, i64 8, !dbg !10
  %b = load i64, ptr %b.p, align 8, !dbg !10
  %s0 = add i64 %a, %b
  %s1 = mul i64 %s0, 3
  %s2 = add i64 %s1, 7
  %s3 = mul i64 %s2, 3
  %s4 = add i64 %s3, 7
  %s5 = mul i64 %s4, 3
  %s6 = add i64 %s5, 7
  %s7 = mul i64 %s6, 3
  %s8 = add i64 %s7, 7
  %s9 = mul i64 %s8, 3
  %out.gep = getelementptr inbounds i64, ptr %out, i64 %i
  store i64 %s9, ptr %out.gep, align 8
  %inc = add nuw nsw i64 %i, 1
  %ec = icmp ult i64 %inc, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret void
}

; CHECK-LABEL: define void @two_fields
; CHECK:       call void @llvm.prefetch.p0

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "two_fields.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "two_fields", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
!10 = !DILocation(line: 5, column: 12, scope: !4)
