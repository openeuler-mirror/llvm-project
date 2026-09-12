; A prefetch names a cache line, not an address. Two delinquent loads whose
; addresses differ by a constant smaller than a line are on the same line on
; every iteration, so the second prefetch fetches a line that is already on its
; way -- an instruction in the loop body and a slot in the memory pipeline for
; nothing.
;
; The difference has to be constant, not merely small at some point: a constant
; difference is the same difference every iteration, so the two addresses never
; drift apart.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=same_line:3:400:10000 --function=same_line:4:400:10000 \
; RUN:     --function=apart:3:400:10000 --function=apart:4:400:10000
; RUN: opt -mtriple=aarch64-unknown-linux-gnu -mcpu=hip09 \
; RUN:     -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -S < %s | FileCheck %s

; From the merge on, the surviving candidate reports the merged entry, so a dump
; without this line cannot be asked what went into it -- and how small the
; slower of the two was is the whole question about restating its distribution
; against the pair's count. `scale=` is the factor it was restated by: a small
; `slower=` with a large `scale=` is one access being spoken of as several.
; RUN: opt -mtriple=aarch64-unknown-linux-gnu -mcpu=hip09 \
; RUN:     -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-verbose-dump -S < %s 2>&1 | FileCheck %s --check-prefix=DUMP
;
; DUMP: [Prefetch] dedup in same_line for {{.*}}dedup.c:5 into {{.*}}dedup.c:4 counts=10000+10000 avgs=400/400 slower=10000 scale=2.00
; The pair a kilobyte apart is not merged, so it is reported on no such line.
; DUMP-NOT: [Prefetch] dedup in apart

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; Two fields of the same 512-byte-strided record, 8 bytes apart.
define i64 @same_line(ptr noundef %a, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %gep.lo = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !8
  %v.lo = load i64, ptr %gep.lo, align 8, !dbg !8
  %off.hi = add nsw i64 %off, 1
  %gep.hi = getelementptr inbounds i64, ptr %a, i64 %off.hi, !dbg !9
  %v.hi = load i64, ptr %gep.hi, align 8, !dbg !9
  %s = add i64 %v.lo, %v.hi
  %f1 = mul i64 %s, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %f9 = mul i64 %f8, 3
  %f10 = add i64 %f9, 7
  %f11 = mul i64 %f10, 3
  %f12 = add i64 %f11, 7
  %f13 = mul i64 %f12, 3
  %f14 = add i64 %f13, 7
  %acc.next = add i64 %acc, %f14
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @same_line
; CHECK-COUNT-1: call void @llvm.prefetch
; CHECK-NOT: call void @llvm.prefetch

; The same pair of loads moved a kilobyte apart. Nothing about one says the
; other has arrived, so both are worth fetching.
define i64 @apart(ptr noundef %a, i64 noundef %n) !dbg !10 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %gep.lo = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !11
  %v.lo = load i64, ptr %gep.lo, align 8, !dbg !11
  %off.hi = add nsw i64 %off, 128
  %gep.hi = getelementptr inbounds i64, ptr %a, i64 %off.hi, !dbg !12
  %v.hi = load i64, ptr %gep.hi, align 8, !dbg !12
  %s = add i64 %v.lo, %v.hi
  %f1 = mul i64 %s, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %f9 = mul i64 %f8, 3
  %f10 = add i64 %f9, 7
  %f11 = mul i64 %f10, 3
  %f12 = add i64 %f11, 7
  %f13 = mul i64 %f12, 3
  %f14 = add i64 %f13, 7
  %acc.next = add i64 %acc, %f14
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

; CHECK-LABEL: define i64 @apart
; CHECK-COUNT-2: call void @llvm.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "dedup.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "same_line", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "apart", scope: !1, file: !1, line: 40, type: !5, scopeLine: 40, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!11 = !DILocation(line: 43, column: 12, scope: !10)
!12 = !DILocation(line: 44, column: 12, scope: !10)
