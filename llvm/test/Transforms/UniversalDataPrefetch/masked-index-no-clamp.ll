; A load read ahead of the loop on an index the loop has not validated is held
; inside an object it cannot leave, which costs a subtract, a compare and a
; select. A hash table's index is already held: `h & 1023` cannot address past
; the thousand-and-twenty-fourth element whatever h is, so the object the clamp
; would point at is one the address is inside of already, and the three
; instructions can never change it.

; RUN: llvm-create-load-profile --output=%t.afdo --function=lookup:5:400:10000 \
; RUN:     --function=lookup_wide:5:400:10000
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=2 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-use-non-faulting-loads=false \
; RUN:     -prefetch-distance-factor=1.0 -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"

@tbl = internal global [1024 x i32] zeroinitializer

define i32 @lookup(ptr noundef %a, ptr noundef %v, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %iv, !dbg !8
  %h = load i64, ptr %a.gep, align 8, !dbg !8
  %m = and i64 %h, 1023, !dbg !9
  %t.gep = getelementptr inbounds [1024 x i32], ptr @tbl, i64 0, i64 %m, !dbg !9
  %i2 = load i32, ptr %t.gep, align 4, !dbg !9
  %i2.ext = sext i32 %i2 to i64, !dbg !10
  %v.gep = getelementptr inbounds i32, ptr %v, i64 %i2.ext, !dbg !10
  %val = load i32, ptr %v.gep, align 4, !dbg !10
  %add = add nsw i32 %sum, %val, !dbg !10
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; The clone reads the table on the speculative index with no clamp between the
; address and the load.
; CHECK-LABEL: define i32 @lookup(
; CHECK: %[[M:.*]] = and i64 %h.pref, 1023
; CHECK-NEXT: %[[G:.*]] = getelementptr [1024 x i32], ptr @tbl, i64 0, i64 %[[M]]
; CHECK-NEXT: %[[I2:.*]] = load i32, ptr %[[G]]
; CHECK-NOT: %ptr.safe
; CHECK: call void @llvm.prefetch.p0(

; A mask wider than the object holds nothing: `h & 4095` reaches four times past
; the end of a thousand-and-twenty-four element table, so the clamp stays.
define i32 @lookup_wide(ptr noundef %a, ptr noundef %v, i64 noundef %n) !dbg !20 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i64, ptr %a, i64 %iv, !dbg !21
  %h = load i64, ptr %a.gep, align 8, !dbg !21
  %m = and i64 %h, 4095, !dbg !22
  %t.gep = getelementptr inbounds [1024 x i32], ptr @tbl, i64 0, i64 %m, !dbg !22
  %i2 = load i32, ptr %t.gep, align 4, !dbg !22
  %i2.ext = sext i32 %i2 to i64, !dbg !23
  %v.gep = getelementptr inbounds i32, ptr %v, i64 %i2.ext, !dbg !23
  %val = load i32, ptr %v.gep, align 4, !dbg !23
  %add = add nsw i32 %sum, %val, !dbg !23
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @lookup_wide(
; CHECK: %ptr.inrange = icmp ule i64 %{{.*}}, 4092
; CHECK: %ptr.safe = select i1 %ptr.inrange, ptr %{{.*}}, ptr @tbl
; CHECK: load i32, ptr %ptr.safe

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "lookup.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "lookup", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
!10 = !DILocation(line: 6, column: 12, scope: !4)
!20 = distinct !DISubprogram(name: "lookup_wide", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!21 = !DILocation(line: 23, column: 12, scope: !20)
!22 = !DILocation(line: 24, column: 12, scope: !20)
!23 = !DILocation(line: 25, column: 12, scope: !20)
