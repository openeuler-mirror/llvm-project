; An indirect address can need more than one loaded value. A sparse matrix read
; as m[row[i]*ncols + col[i]] takes two, and neither is reached through the
; other: both are indexed by the induction variable alone, so both are as safe
; to read ahead as the single index load of b[a[i]] is. Treating a second such
; load as evidence that the address chain is three deep gave up on the whole
; access.
;
; They are separate arrays with separate miss behaviour, so each one's prefetch
; is scheduled from its own profiled latency rather than from a single number
; standing in for both.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=two_index:2:300:10000 --function=two_index:3:100:10000 \
; RUN:     --function=two_index:4:400:10000 \
; RUN:     --function=deep:4:400:10000
; RUN: opt -passes=universal-data-prefetch -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 -prefetch-top-n=1 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @two_index(ptr noundef %r, ptr noundef %c, ptr noundef %m,
                      i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %entry ], [ %add, %loop ]
  %r.gep = getelementptr inbounds i32, ptr %r, i64 %i, !dbg !8
  %rv = load i32, ptr %r.gep, align 4, !dbg !8
  %c.gep = getelementptr inbounds i32, ptr %c, i64 %i, !dbg !9
  %cv = load i32, ptr %c.gep, align 4, !dbg !9
  %row = mul nsw i32 %rv, 4096
  %idx = add nsw i32 %row, %cv
  %idx.ext = sext i32 %idx to i64, !dbg !10
  %m.gep = getelementptr inbounds i32, ptr %m, i64 %idx.ext, !dbg !10
  %v = load i32, ptr %m.gep, align 4, !dbg !10
  %add = add nsw i32 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @two_index

; r[] misses for 300 cycles and c[] for 100, so their prefetches are scheduled
; at different distances rather than at one number standing in for both.
; CHECK: %[[ROFF:[0-9]+]] = add i64 %{{[0-9]+}}, 468
; CHECK: %[[RADDR:scevgep[0-9]*]] = getelementptr i8, ptr %r, i64 %[[ROFF]]
; CHECK: %[[COFF:[0-9]+]] = add i64 %{{[0-9]+}}, 336
; CHECK: %[[CADDR:scevgep[0-9]*]] = getelementptr i8, ptr %c, i64 %[[COFF]]

; Both index arrays are read ahead at the clamped induction variable and the
; address is rebuilt from the two values they return.
; CHECK: %safe_iv = select
; CHECK: %c.gep.pref = getelementptr inbounds i32, ptr %c, i64 %safe_iv
; CHECK: %r.gep.pref = getelementptr inbounds i32, ptr %r, i64 %safe_iv
; CHECK: %cv.pref = load i32, ptr %c.gep.pref
; CHECK: %rv.pref = load i32, ptr %r.gep.pref
; CHECK: %row.pref = mul nsw i32 %rv.pref, 4096
; CHECK: %idx.pref = add nsw i32 %row.pref, %cv.pref
; CHECK: %idx.ext.pref = sext i32 %idx.pref to i64
; CHECK: %m.gep.pref = getelementptr inbounds i32, ptr %m, i64 %idx.ext.pref

; All three lines get a prefetch and no more than three.
; CHECK: call void @llvm.prefetch.p0(ptr %m.gep.pref,
; CHECK: call void @llvm.prefetch.p0(ptr %[[CADDR]],
; CHECK: call void @llvm.prefetch.p0(ptr %[[RADDR]],
; CHECK-NOT: call void @llvm.prefetch

; A load whose own address comes from another load is a different matter: the
; index it is read at is unvalidated memory data that no clamp bounds, so
; reading it ahead of the loop is not the same speculation at all.
define i32 @deep(ptr noundef %a, ptr noundef %b, ptr noundef %c,
                 i64 noundef %n) !dbg !11 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %i, !dbg !12
  %av = load i32, ptr %a.gep, align 4, !dbg !12
  %av.ext = sext i32 %av to i64
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %av.ext, !dbg !13
  %bv = load i32, ptr %b.gep, align 4, !dbg !13
  %bv.ext = sext i32 %bv to i64, !dbg !14
  %c.gep = getelementptr inbounds i32, ptr %c, i64 %bv.ext, !dbg !14
  %v = load i32, ptr %c.gep, align 4, !dbg !14
  %add = add nsw i32 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @deep
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "sparse.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "two_index", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
!10 = !DILocation(line: 5, column: 12, scope: !4)
!11 = distinct !DISubprogram(name: "deep", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 42, column: 12, scope: !11)
!13 = !DILocation(line: 43, column: 12, scope: !11)
!14 = !DILocation(line: 44, column: 12, scope: !11)
