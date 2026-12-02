; Reaching &v[tbl[a[i]]] ahead of the loop means reading tbl[] at an index the
; loop has not validated. The clone can be allowed to do that when the address
; is held inside an object mapped for its whole extent, which costs a subtract,
; a compare and a select -- but a table reached through a pointer argument is no
; such object, and the candidate is then given up entirely. That is the common
; shape: the table is a parameter, not a global.
;
; SVE's non-faulting load answers zero where an ordinary load would fault, which
; is the same wrong-index-rather-than-a-fault the clamp buys, without needing an
; object to point at. Setting the first-fault register before each one is what
; makes it hold, so it is only used where nothing else in the function reads
; that register.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=lookup:5:400:10000 \
; RUN:     --function=lookup_global:5:400:10000 \
; RUN:     --function=lookup_ffr:5:400:10000
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=1 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -S < %s | FileCheck %s
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=1 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -prefetch-use-non-faulting-loads=false \
; RUN:     -S < %s | FileCheck %s --check-prefix=OFF
; RUN: opt -mtriple=x86_64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=1 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -S < %s | FileCheck %s --check-prefix=OFF

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"

@gtbl = internal global [4096 x i32] zeroinitializer

; The table is a pointer argument, so there is nothing to clamp the address to.
define i32 @lookup(ptr noundef %a, ptr noundef %tbl, ptr noundef %v, i64 noundef %n) #0 !dbg !4 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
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
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @lookup(
; CHECK: %[[TG:.*]] = getelementptr i32, ptr %tbl, i64 %i1.ext.pref
; CHECK-NEXT: call void @llvm.aarch64.sve.setffr()
; CHECK-NEXT: %[[PG:.*]] = call <vscale x 4 x i1> @llvm.aarch64.sve.ptrue.nxv4i1(i32 1)
; CHECK-NEXT: %[[V:.*]] = call <vscale x 4 x i32> @llvm.aarch64.sve.ldnf1.nxv4i32(<vscale x 4 x i1> %[[PG]], ptr %[[TG]])
; CHECK-NEXT: %i2.pref = extractelement <vscale x 4 x i32> %[[V]], i64 0
; CHECK: call void @llvm.prefetch.p0(

; Without the instruction there is nothing to make the read safe, so the
; candidate is given up as it was before.
; OFF-LABEL: define i32 @lookup(
; OFF-NOT: call void @llvm.prefetch.p0(
; OFF-LABEL: define i32 @lookup_global(

; The same loop over a table that is a global. An object to clamp the address
; inside of is three instructions and no register state, so it stays preferred.
define i32 @lookup_global(ptr noundef %a, ptr noundef %v, i64 noundef %n) #0 !dbg !14 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !18
  %i1 = load i32, ptr %a.gep, align 4, !dbg !18
  %i1.ext = sext i32 %i1 to i64, !dbg !19
  %t.gep = getelementptr inbounds i32, ptr @gtbl, i64 %i1.ext, !dbg !19
  %i2 = load i32, ptr %t.gep, align 4, !dbg !19
  %i2.ext = sext i32 %i2 to i64, !dbg !20
  %v.gep = getelementptr inbounds i32, ptr %v, i64 %i2.ext, !dbg !20
  %val = load i32, ptr %v.gep, align 4, !dbg !20
  %add = add nsw i32 %sum, %val, !dbg !20
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @lookup_global(
; CHECK: %ptr.safe = select i1 %ptr.inrange, ptr %t.gep.pref, ptr @gtbl
; CHECK: %i2.pref = load i32, ptr %ptr.safe
; CHECK-NOT: llvm.aarch64.sve.ldnf1
; CHECK: call void @llvm.prefetch.p0(

; The same loop again, in a function that reads the first-fault register. The
; setffr each non-faulting load needs would destroy what that read is for, so
; the candidate is given up rather than the register taken over.
define i32 @lookup_ffr(ptr noundef %a, ptr noundef %tbl, ptr noundef %v, i64 noundef %n) #0 !dbg !24 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !28
  %i1 = load i32, ptr %a.gep, align 4, !dbg !28
  %i1.ext = sext i32 %i1 to i64, !dbg !29
  %t.gep = getelementptr inbounds i32, ptr %tbl, i64 %i1.ext, !dbg !29
  %i2 = load i32, ptr %t.gep, align 4, !dbg !29
  %i2.ext = sext i32 %i2 to i64, !dbg !30
  %v.gep = getelementptr inbounds i32, ptr %v, i64 %i2.ext, !dbg !30
  %val = load i32, ptr %v.gep, align 4, !dbg !30
  %add = add nsw i32 %sum, %val, !dbg !30
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  %ffr = call <vscale x 16 x i1> @llvm.aarch64.sve.rdffr()
  %bit = extractelement <vscale x 16 x i1> %ffr, i64 0
  %z = zext i1 %bit to i32
  %r = add i32 %add, %z
  ret i32 %r
}

declare <vscale x 16 x i1> @llvm.aarch64.sve.rdffr()

; CHECK-LABEL: define i32 @lookup_ffr(
; CHECK-NOT: call void @llvm.prefetch.p0(

attributes #0 = { "target-features"="+sve" }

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
!14 = distinct !DISubprogram(name: "lookup_global", scope: !1, file: !1, line: 21, type: !5, scopeLine: 21, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!18 = !DILocation(line: 24, column: 12, scope: !14)
!19 = !DILocation(line: 25, column: 12, scope: !14)
!20 = !DILocation(line: 26, column: 12, scope: !14)
!24 = distinct !DISubprogram(name: "lookup_ffr", scope: !1, file: !1, line: 41, type: !5, scopeLine: 41, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!28 = !DILocation(line: 44, column: 12, scope: !24)
!29 = !DILocation(line: 45, column: 12, scope: !24)
!30 = !DILocation(line: 46, column: 12, scope: !24)
