; dat[mid[a[i]]] is three loads deep, and the address of the last is not known
; until the first two have been read. The prefetch of dat[] is therefore
; preceded by a clone that reads a[] and then mid[] some distance ahead, and
; that clone's read of mid[] is itself a load that can miss -- so it needs a
; prefetch of its own, in the same way the read of a[] does.
;
; Where it has to be issued does not follow from the data prefetch's distance
; alone. The clone reads mid[] at n, so covering that read means issuing at n
; plus what mid[] costs; and reaching that address means reading a[] at that
; further distance, which pushes the prefetch covering a[] out again by the same
; reasoning. Each load is scheduled from the loads it feeds rather than from the
; end of the chain, so a chain of any depth resolves.
;
; -prefetch-top-n=1 leaves only the load at the end of the chain a candidate, so
; what is generated is one schedule rather than three overlapping ones.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=chain3:3:150:10000 \
; RUN:     --function=chain3:4:250:10000 \
; RUN:     --function=chain3:5:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-top-n=1 -prefetch-use-ring-buffer=false \
; RUN:     -prefetch-max-miss-density=0 -prefetch-distance-factor=1.0 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

@mid = internal global [4096 x i32] zeroinitializer
@dat = internal global [4096 x i32] zeroinitializer

define i32 @chain3(ptr noundef %a, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !8
  %i1 = load i32, ptr %a.gep, align 4, !dbg !8
  %i1.ext = sext i32 %i1 to i64, !dbg !9
  %m.gep = getelementptr inbounds i32, ptr @mid, i64 %i1.ext, !dbg !9
  %i2 = load i32, ptr %m.gep, align 4, !dbg !9
  %i2.ext = sext i32 %i2 to i64, !dbg !10
  %d.gep = getelementptr inbounds i32, ptr @dat, i64 %i2.ext, !dbg !10
  %val = load i32, ptr %d.gep, align 4, !dbg !10
  %add = add nsw i32 %sum, %val, !dbg !10
  %iv.next = add nuw nsw i64 %iv, 1
  %ec = icmp slt i64 %iv.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i32 %add
}

; The clone that reaches &dat[...], reading a[] and then mid[] at the data
; prefetch's own distance.
; CHECK-LABEL: define i32 @chain3
; CHECK: %i1.pref = load i32, ptr %a.gep.pref
; CHECK: %m.gep.pref = getelementptr i32, ptr @mid, i64 %i1.ext.pref
; CHECK: %i2.pref = load i32, ptr %ptr.safe
; CHECK: %d.gep.pref = getelementptr i32, ptr @dat, i64 %i2.ext.pref
; CHECK: call void @llvm.prefetch.p0(ptr %d.gep.pref,

; The prefetch covering that read of mid[]: a second clone, reading a[] further
; ahead than the first did, and prefetching where mid[] will then be read.
; CHECK: %i1.deep = load i32, ptr %a.gep.deep
; CHECK: %m.gep.deep = getelementptr i32, ptr @mid, i64 %i1.ext.deep
; CHECK: call void @llvm.prefetch.p0(ptr %m.gep.deep,

; And the prefetch covering a[], which is affine and needs no clone. It runs
; further ahead than either read of a[] above.
; CHECK: call void @llvm.prefetch.p0(ptr %scevgep,

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "chain.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "chain3", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
!9 = !DILocation(line: 5, column: 12, scope: !4)
!10 = !DILocation(line: 6, column: 12, scope: !4)
