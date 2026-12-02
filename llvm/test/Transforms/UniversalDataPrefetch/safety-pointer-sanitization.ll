; The address slice stops at the loads the induction variable alone reaches:
; a[i + distance] is read at an address the clamp keeps inside the range the
; loop itself visits, but b[a[i + distance]] is read at an address a value from
; memory decides, and no clamp on the induction variable bounds it.
;
; It is bounded by the object it reads from, though, when that object is one
; the loop cannot unmap -- a global definition or an alloca. Holding the
; address inside that object costs a subtract, a compare and a select, and
; turns what would have been a fault into a wrong index and one wasted
; prefetch. A pointer the caller passed in has no such extent, and the load is
; rejected as before.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=global_table:4:400:10000 \
; RUN:     --function=opaque_table:4:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -prefetch-top-n=1 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; 4096 i16s, so an address is in range when it is at most 8190 bytes past the
; base.
@tbl = internal constant [4096 x i16] zeroinitializer

define i32 @global_table(ptr noundef %a, ptr noundef %v, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !8
  %k = load i32, ptr %a.gep, align 4, !dbg !8
  %k.ext = sext i32 %k to i64
  %t.gep = getelementptr inbounds i16, ptr @tbl, i64 %k.ext
  %t = load i16, ptr %t.gep, align 2
  %t.ext = sext i16 %t to i64, !dbg !9
  %v.gep = getelementptr inbounds i32, ptr %v, i64 %t.ext, !dbg !9
  %val = load i32, ptr %v.gep, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; The table read runs on the clamped address, and at alignment 1: knowing the
; address is inside the object says nothing about where in it it lands.
; CHECK-LABEL: define i32 @global_table
; CHECK: %[[OFF:[0-9]+]] = sub i64 %{{[0-9]+}}, ptrtoint (ptr @tbl to i64)
; CHECK: %ptr.inrange = icmp ule i64 %[[OFF]], 8190
; CHECK: %ptr.safe = select i1 %ptr.inrange, ptr %t.gep.pref, ptr @tbl
; CHECK: %t.pref = load i16, ptr %ptr.safe, align 1
; CHECK: %v.gep.pref = getelementptr i32, ptr %v, i64 %t.ext.pref
; CHECK: call void @llvm.prefetch.p0(ptr %v.gep.pref,

; The same loop reading through a pointer the caller supplied.
define i32 @opaque_table(ptr noundef %a, ptr noundef %v, ptr noundef %tbl,
                         i64 noundef %n) !dbg !10 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !11
  %k = load i32, ptr %a.gep, align 4, !dbg !11
  %k.ext = sext i32 %k to i64
  %t.gep = getelementptr inbounds i16, ptr %tbl, i64 %k.ext
  %t = load i16, ptr %t.gep, align 2
  %t.ext = sext i16 %t to i64, !dbg !12
  %v.gep = getelementptr inbounds i32, ptr %v, i64 %t.ext, !dbg !12
  %val = load i32, ptr %v.gep, align 4, !dbg !12
  %add = add nsw i32 %sum, %val, !dbg !12
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @opaque_table
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "table.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "global_table", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "opaque_table", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 33, column: 12, scope: !10)
!12 = !DILocation(line: 34, column: 12, scope: !10)
