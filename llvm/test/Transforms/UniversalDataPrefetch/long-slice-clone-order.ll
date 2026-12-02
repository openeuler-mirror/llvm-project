; The prefetch's address is built by cloning the delinquent load's address
; slice in dependency order, so that each clone finds the clones of the values
; it reads. That order came from walking a list the slice assembles on demand,
; and the walk outlived the list: the range was taken over a temporary that
; died at the end of the expression.
;
; A short slice hid it, the list being small enough to live inside the object
; and the memory still holding what it held. Past the inline capacity the list
; is allocated away from the object and freed with it, and the order comes out
; of freed memory. Clones then get built before what they read, take over the
; loop's own values instead, and the result is a use above its definition --
; a module that does not verify.
;
; This slice is long enough to be allocated. A linear probe over a hash table
; is where that length comes from: the loop walks a few buckets on from where
; the hash lands, and every step of the walk is part of the address.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=probe:2:12:100000 \
; RUN:     --function=probe:3:200:100000:250:4
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define void @probe(ptr noalias noundef %vec, ptr noalias noundef %tab,
                   i32 noundef %mask) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  %base = load ptr, ptr %vec, align 8
  %a.gep = getelementptr i32, ptr %base, i64 %i, !dbg !8
  %hv = load i32, ptr %a.gep, align 4, !dbg !8
  %p0 = and i32 %hv, %mask
  %s1 = add i32 %p0, 1
  %p1 = and i32 %s1, %mask
  %s2 = add i32 %p1, 1
  %p2 = and i32 %s2, %mask
  %s3 = add i32 %p2, 1
  %p3 = and i32 %s3, %mask
  %s4 = add i32 %p3, 1
  %p4 = and i32 %s4, %mask
  %s5 = add i32 %p4, 1
  %p5 = and i32 %s5, %mask
  %s6 = add i32 %p5, 1
  %p6 = and i32 %s6, %mask
  %s7 = add i32 %p6, 1
  %p7 = and i32 %s7, %mask
  %s8 = add i32 %p7, 1
  %p8 = and i32 %s8, %mask
  %z = zext i32 %p8 to i64
  %t.gep = getelementptr i64, ptr %tab, i64 %z
  %v = load i64, ptr %t.gep, align 8, !dbg !9
  %inc = add i64 %i, 1
  %ec = icmp ult i64 %i, 100000
  br i1 %ec, label %loop, label %exit

exit:
  ret void
}

; Every value the prefetch address is built from is a clone of its own, ending
; at a clone of the whole probe walk. Nothing here may name the loop's values,
; which are all defined below the point the clones go in.
; CHECK-LABEL: define void @probe
; CHECK:       [[BASE:%.*]] = load ptr, ptr %vec
; CHECK:       [[GEP:%.*]] = getelementptr i32, ptr [[BASE]], i64 %safe_iv
; CHECK:       [[HV:%.*]] = load i32, ptr [[GEP]]
; CHECK:       [[P0:%.*]] = and i32 [[HV]], %mask
; CHECK:       [[Z:%.*]] = zext i32 %p8{{[^ ]+}} to i64
; CHECK-NEXT:  [[T:%.*]] = getelementptr i64, ptr %tab, i64 [[Z]]
; CHECK-NEXT:  call void @llvm.prefetch.p0(ptr [[T]]

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "probe.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
