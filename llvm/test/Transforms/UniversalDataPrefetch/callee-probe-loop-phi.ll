; A PHI a callee loop carries is refused because what it holds was walked to,
; and walking it here is the work the prefetch was supposed to get ahead of.
; A linear probe does no walking. The value its back edge brings is arithmetic
; over the PHI and things the loop does not change, so no iteration had to read
; anything to get where it is, and the load in the loop reads at the entry
; value on the first one. That value is the first bucket -- the cold line the
; prefetch is for -- so the PHI stands for it.
;
; The two conditions are separately load-bearing. callee-merged-address.ll
; covers the load below the loop, which reads only what the last iteration
; left; the walk below covers the back edge that has to dereference to advance.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=probe:5:400:10000 --function=walk:3:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=100 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; probe(t, h): rep = t->rep; mask = rep->mask; table = rep->table;
;              for (k = 0; k != 4; ++k) { v = table[h & mask]; ... h = (h & mask) + 1; }
define ptr @probe(ptr noundef %t, i32 noundef %h) noinline !dbg !10 {
entry:
  %rep = load ptr, ptr %t, align 8, !dbg !11
  %maskp = getelementptr inbounds i8, ptr %rep, i64 8, !dbg !12
  %mask = load i32, ptr %maskp, align 8, !dbg !12
  %table = load ptr, ptr %rep, align 8, !dbg !13
  br label %loop, !dbg !13

loop:
  %hp = phi i32 [ %h, %entry ], [ %adv, %loop ], !dbg !14
  %k = phi i32 [ 0, %entry ], [ %k.next, %loop ]
  %idx = and i32 %hp, %mask, !dbg !14
  %zidx = zext i32 %idx to i64, !dbg !14
  %slot = getelementptr inbounds i64, ptr %table, i64 %zidx, !dbg !14
  %v = load i64, ptr %slot, align 8, !dbg !14
  %hit = icmp eq i64 %v, -1
  %adv = add i32 %idx, 1
  %k.next = add i32 %k, 1
  %done = icmp eq i32 %k.next, 4
  %stop = or i1 %hit, %done
  br i1 %stop, label %out, label %loop, !dbg !14

out:
  ret ptr %slot, !dbg !15
}

define void @query(ptr noundef %t, ptr noundef %hs, i64 noundef %n,
                   ptr noundef %res) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %hgep = getelementptr inbounds i32, ptr %hs, i64 %i
  %h = load i32, ptr %hgep, align 4
  %r = call ptr @probe(ptr %t, i32 %h), !dbg !8
  %rgep = getelementptr inbounds ptr, ptr %res, i64 %i
  store ptr %r, ptr %rgep, align 8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  ret void
}

; The hash value of a later iteration is read, masked with the table's own
; mask, and the bucket it lands on is what the prefetch is issued for.
; CHECK-LABEL: define void @query
; CHECK: %[[H:.*]] = load i32, ptr %{{.*}}pref{{.*}}, align 4
; CHECK: %[[REP:.*]] = load ptr, ptr %t
; CHECK: %[[MASKP:.*]] = getelementptr i8, ptr %[[REP]], i64 8
; CHECK: %[[MASK:.*]] = load i32, ptr %[[MASKP]]
; CHECK: %[[IDX:.*]] = and i32 %[[H]], %[[MASK]]
; CHECK: %[[Z:.*]] = zext i32 %[[IDX]] to i64
; CHECK: %[[TABLE:.*]] = load ptr, ptr %[[REP]]
; CHECK: %[[SLOT:.*]] = getelementptr i64, ptr %[[TABLE]], i64 %[[Z]]
; CHECK: call void @llvm.prefetch.p0(ptr %[[SLOT]]

; walk(head, k): the same shape, except the back edge has to read the current
; node to reach the next one. Reaching what the PHI holds means running the
; walk, so the candidate is given up.
define i64 @walk(ptr noundef %head, i32 noundef %k) noinline !dbg !20 {
entry:
  br label %loop, !dbg !21

loop:
  %p = phi ptr [ %head, %entry ], [ %next, %loop ], !dbg !21
  %j = phi i32 [ 0, %entry ], [ %j.next, %loop ]
  %vp = getelementptr inbounds i8, ptr %p, i64 8, !dbg !22
  %v = load i64, ptr %vp, align 8, !dbg !22
  %next = load ptr, ptr %p, align 8, !dbg !21
  %j.next = add i32 %j, 1
  %done = icmp eq i32 %j.next, %k
  br i1 %done, label %out, label %loop, !dbg !21

out:
  ret i64 %v, !dbg !23
}

define i64 @walk_all(ptr noundef %heads, i64 noundef %n) !dbg !24 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %hgep = getelementptr inbounds ptr, ptr %heads, i64 %i
  %hd = load ptr, ptr %hgep, align 8
  %v = call i64 @walk(ptr %hd, i32 4), !dbg !25
  %add = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i64 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i64 %res
}

; CHECK-LABEL: define i64 @walk_all
; CHECK-NOT: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "probe.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "query", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 2, column: 12, scope: !10)
!12 = !DILocation(line: 3, column: 12, scope: !10)
!13 = !DILocation(line: 4, column: 12, scope: !10)
!14 = !DILocation(line: 6, column: 12, scope: !10)
!15 = !DILocation(line: 8, column: 12, scope: !10)
!20 = distinct !DISubprogram(name: "walk", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!21 = !DILocation(line: 32, column: 12, scope: !20)
!22 = !DILocation(line: 33, column: 12, scope: !20)
!23 = !DILocation(line: 35, column: 12, scope: !20)
!24 = distinct !DISubprogram(name: "walk_all", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!25 = !DILocation(line: 43, column: 12, scope: !24)
