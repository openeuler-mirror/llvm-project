; Reaching &v[p->f] ahead of the loop, with p = a[i], means reading p->f for a
; p the loop has not got to yet. No object bounds that address, so where there
; is no non-faulting load to read it with -- any target without SVE -- the
; candidate used to be given up. But the source only reads p->f under its own
; `p != null` test, and p is read from memory no iteration writes, so the
; clone can run a copy of that test on its own p and read p->f as an ordinary
; load inside the arm the copy admits.
;
; Under the default -prefetch-unsafe-load-mechanism=auto that copy is made
; only where the target has no non-faulting load; an SVE target keeps ldnf1,
; byte for byte. `branch` makes it there too, `nonfaulting` nowhere.
;
; @guard_unstable: a store in the loop may write a[], so the clone's p need not
; be the p the source will test at that iteration, and a copy of the test on it
; proves nothing.
;
; @guard_rejoined: the null arm falls into the very block that reads p->f. The
; non-null successor is that block, so it dominates the load, but the edge to
; it does not: the source reads p->f on null as well, and its test is not what
; keeps the read safe.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=chase_guarded:5:400:10000 \
; RUN:     --function=guard_unstable:5:400:10000 \
; RUN:     --function=guard_rejoined:5:400:10000
; RUN: opt -mtriple=x86_64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=1 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -S < %s | FileCheck %s
; RUN: opt -mtriple=x86_64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=1 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 \
; RUN:     -prefetch-unsafe-load-mechanism=nonfaulting \
; RUN:     -S < %s | FileCheck %s --check-prefix=OFF
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=1 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 -S < %s | FileCheck %s --check-prefix=SVE
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=1 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 \
; RUN:     -prefetch-unsafe-load-mechanism=branch \
; RUN:     -S < %s | FileCheck %s --check-prefix=BR
; RUN: opt -mtriple=x86_64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-top-n=1 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 \
; RUN:     -prefetch-distance-factor=1.0 \
; RUN:     -prefetch-guard-stable-index-loads=false \
; RUN:     -S < %s | FileCheck %s --check-prefix=UNSTABLE

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"

%struct.node = type { i64, i32 }

define i32 @chase_guarded(ptr noundef %a, ptr noundef %v, i64 noundef %n) #0 !dbg !4 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %latch ]
  %sum = phi i32 [ 0, %entry ], [ %sum.next, %latch ]
  %a.gep = getelementptr inbounds ptr, ptr %a, i64 %iv, !dbg !8
  %p = load ptr, ptr %a.gep, align 8, !dbg !8
  %isnull = icmp eq ptr %p, null
  br i1 %isnull, label %latch, label %body

body:
  %f.gep = getelementptr inbounds %struct.node, ptr %p, i64 0, i32 1, !dbg !9
  %x = load i32, ptr %f.gep, align 4, !dbg !9
  %x.ext = sext i32 %x to i64, !dbg !10
  %v.gep = getelementptr inbounds i32, ptr %v, i64 %x.ext, !dbg !10
  %val = load i32, ptr %v.gep, align 4, !dbg !10
  %add = add nsw i32 %sum, %val, !dbg !10
  br label %latch

latch:
  %sum.next = phi i32 [ %sum, %loop ], [ %add, %body ]
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %sum.next
}

; The copy of the test is on the clone's own p, and the cloned p->f, the load of
; v[] it feeds and the prefetch all sit in the arm it admits.
; CHECK-LABEL: define i32 @chase_guarded(
; CHECK:       %p.pref = load ptr, ptr
; CHECK:       %pref.nonnull = icmp ne ptr %p.pref, null
; CHECK-NEXT:  br i1 %pref.nonnull, label %[[GUARDED:pref.guarded[^ ,]*]], label %[[TAIL:pref.tail[^ ,]*]]
; CHECK:       [[GUARDED]]:
; CHECK-NEXT:  %x.pref = load i32, ptr
; CHECK:       call void @llvm.prefetch.p0(
; CHECK:       br label %[[TAIL]]
; CHECK:       [[TAIL]]:
; CHECK-NOT:   llvm.aarch64.sve

; OFF-LABEL:   define i32 @chase_guarded(
; OFF-NOT:     call void @llvm.prefetch.p0(
; OFF-NOT:     pref.guarded
; OFF-LABEL:   define i32 @guard_unstable(

; An SVE target is left as it was: the non-faulting load, no branch.
; SVE-LABEL:   define i32 @chase_guarded(
; SVE-NOT:     pref.guarded
; SVE:         call <vscale x 4 x i32> @llvm.aarch64.sve.ldnf1.nxv4i32(
; SVE:         call void @llvm.prefetch.p0(
; SVE-NOT:     pref.guarded
; SVE-LABEL:   define i32 @guard_unstable(

; BR-LABEL:    define i32 @chase_guarded(
; BR-NOT:      llvm.aarch64.sve.ldnf1
; BR:          %pref.nonnull = icmp ne ptr %p.pref, null
; BR:          pref.guarded
; BR:          call void @llvm.prefetch.p0(
; BR-LABEL:    define i32 @guard_unstable(

; The store through %w may write a[]: the copy of the test would be run on a
; value the source need not see at that iteration.
define i32 @guard_unstable(ptr noundef %a, ptr noundef %w, ptr noundef %v, i64 noundef %n) #0 !dbg !14 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %latch ]
  %sum = phi i32 [ 0, %entry ], [ %sum.next, %latch ]
  %a.gep = getelementptr inbounds ptr, ptr %a, i64 %iv, !dbg !18
  %p = load ptr, ptr %a.gep, align 8, !dbg !18
  %isnull = icmp eq ptr %p, null
  br i1 %isnull, label %latch, label %body

body:
  %f.gep = getelementptr inbounds %struct.node, ptr %p, i64 0, i32 1, !dbg !19
  %x = load i32, ptr %f.gep, align 4, !dbg !19
  %x.ext = sext i32 %x to i64, !dbg !20
  %v.gep = getelementptr inbounds i32, ptr %v, i64 %x.ext, !dbg !20
  %val = load i32, ptr %v.gep, align 4, !dbg !20
  %add = add nsw i32 %sum, %val, !dbg !20
  %w.gep = getelementptr inbounds ptr, ptr %w, i64 %iv
  store ptr null, ptr %w.gep, align 8
  br label %latch

latch:
  %sum.next = phi i32 [ %sum, %loop ], [ %add, %body ]
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %sum.next
}

; CHECK-LABEL: define i32 @guard_unstable(
; CHECK-NOT:   pref.guarded
; CHECK-NOT:   call void @llvm.prefetch.p0(

; With -prefetch-guard-stable-index-loads=false the store is not asked about,
; and the copy is made anyway.
; UNSTABLE-LABEL: define i32 @guard_unstable(
; UNSTABLE:       %pref.nonnull = icmp ne ptr %p.pref, null
; UNSTABLE:       pref.guarded
; UNSTABLE:       call void @llvm.prefetch.p0(
; UNSTABLE-LABEL: define i32 @guard_rejoined(
; UNSTABLE-NOT:   pref.guarded

; The null arm joins the block that reads p->f, so the source reads it on null
; too and its test guards nothing.
define i32 @guard_rejoined(ptr noundef %a, ptr noundef %v, ptr noundef %dflt, i64 noundef %n) #0 !dbg !24 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %body ]
  %sum = phi i32 [ 0, %entry ], [ %add, %body ]
  %a.gep = getelementptr inbounds ptr, ptr %a, i64 %iv, !dbg !28
  %p = load ptr, ptr %a.gep, align 8, !dbg !28
  %isnull = icmp eq ptr %p, null
  br i1 %isnull, label %fixup, label %body

fixup:
  store i32 0, ptr %dflt, align 4
  br label %body

body:
  %f.gep = getelementptr inbounds %struct.node, ptr %p, i64 0, i32 1, !dbg !29
  %x = load i32, ptr %f.gep, align 4, !dbg !29
  %x.ext = sext i32 %x to i64, !dbg !30
  %v.gep = getelementptr inbounds i32, ptr %v, i64 %x.ext, !dbg !30
  %val = load i32, ptr %v.gep, align 4, !dbg !30
  %add = add nsw i32 %sum, %val, !dbg !30
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; CHECK-LABEL: define i32 @guard_rejoined(
; CHECK-NOT:   pref.guarded
; CHECK-NOT:   call void @llvm.prefetch.p0(
; CHECK:       ret i32

attributes #0 = { "target-features"="+sve" }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "guarded.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "chase_guarded", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
!10 = !DILocation(line: 6, column: 12, scope: !4)
!14 = distinct !DISubprogram(name: "guard_unstable", scope: !1, file: !1, line: 21, type: !5, scopeLine: 21, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!18 = !DILocation(line: 24, column: 12, scope: !14)
!19 = !DILocation(line: 25, column: 12, scope: !14)
!20 = !DILocation(line: 26, column: 12, scope: !14)
!24 = distinct !DISubprogram(name: "guard_rejoined", scope: !1, file: !1, line: 41, type: !5, scopeLine: 41, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!28 = !DILocation(line: 44, column: 12, scope: !24)
!29 = !DILocation(line: 45, column: 12, scope: !24)
!30 = !DILocation(line: 46, column: 12, scope: !24)
