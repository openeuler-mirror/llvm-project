; The slice reaching a delinquent load is cloned at the header on an advanced
; induction variable, and a load in it is read from an address the loop has not
; got to yet. That is what has to be kept in bounds. A load whose address does
; not vary with the iteration is not like that -- the clone reads it exactly
; where the loop reads it -- and needs no bounding at all.
;
; SCEV answers that question for an address built out of pointers the loop does
; not recompute, and gets it wrong for one read out of memory. A hash table
; reached as this->rep->mask is the ordinary shape: the field holding the rep
; pointer is at a fixed address and no iteration writes it, so both reads land
; in the same place every time, but SCEV cannot see through the first load and
; calls the second's address loop-variant. Read as an indirection to be bounded,
; it was rejected for want of an object to bound it in, and the whole candidate
; went with it.
;
; The chase is inside the guarded block, where it survived LICM, and that is
; where the delinquent load is too -- so it is on the path to the load, which is
; the pass's standing condition for hoisting a slice to the header.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=query:3:4:100000 \
; RUN:     --function=query:6:200:100000:250:4
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

%struct.Rep = type { i32, ptr }

define void @query(ptr noalias noundef %this, ptr noalias noundef %keys,
                   i64 noundef %n) !dbg !4 {
entry:
  %rep.p = getelementptr inbounds i8, ptr %this, i64 8
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %latch ]
  %k.gep = getelementptr inbounds i32, ptr %keys, i64 %i, !dbg !8
  %k = load i32, ptr %k.gep, align 4, !dbg !8
  %tag = lshr i32 %k, 28
  %hit = icmp eq i32 %tag, 7
  br i1 %hit, label %probe, label %latch

probe:
  ; Two reads at addresses that never move, which LICM could not hoist out of
  ; the guard and SCEV cannot see past.
  %rep = load ptr, ptr %rep.p, align 8
  %mask.p = getelementptr inbounds i8, ptr %rep, i64 0
  %mask = load i32, ptr %mask.p, align 4
  %tab.p = getelementptr inbounds i8, ptr %rep, i64 8
  %tab = load ptr, ptr %tab.p, align 8
  %slot = and i32 %k, %mask
  %slotz = zext i32 %slot to i64
  %item = getelementptr inbounds i64, ptr %tab, i64 %slotz, !dbg !9
  %v = load i64, ptr %item, align 8, !dbg !9
  %use = add i64 %v, 1
  br label %latch

latch:
  %inc = add nuw nsw i64 %i, 1
  %ec = icmp ult i64 %inc, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret void
}

; The chase is cloned as it stands, read from the same place the loop reads it
; and clamped nowhere, because neither of its addresses moved. Only the key load
; is advanced, and it alone is clamped.
; CHECK-LABEL: define void @query
; CHECK:       [[SAFE:%.*]] = select i1 %{{.*}}, i64 %{{.*}}, i64 %loop_bound
; CHECK:       [[REP:%.*]] = load ptr, ptr %rep.p
; CHECK:       [[MP:%.*]] = getelementptr i8, ptr [[REP]], i64 0
; CHECK:       [[M:%.*]] = load i32, ptr [[MP]]
; CHECK:       [[KG:%.*]] = getelementptr i32, ptr %keys, i64 [[SAFE]]
; CHECK:       [[TP:%.*]] = getelementptr i8, ptr [[REP]], i64 8
; CHECK:       [[T:%.*]] = load ptr, ptr [[TP]]
; CHECK:       [[K:%.*]] = load i32, ptr [[KG]]
; CHECK:       [[S:%.*]] = and i32 [[K]], [[M]]
; CHECK:       [[SZ:%.*]] = zext i32 [[S]] to i64
; CHECK:       [[IT:%.*]] = getelementptr i64, ptr [[T]], i64 [[SZ]]
; CHECK-NEXT:  call void @llvm.prefetch.p0(ptr [[IT]]

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "query.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "query", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 7, column: 12, scope: !4)
