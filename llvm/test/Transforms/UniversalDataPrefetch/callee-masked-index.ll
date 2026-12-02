; A hash table's address is not an affine function of anything: it is a hash of
; what the loop read, and-ed with a size the program loaded. Nothing about it
; can be advanced in closed form. What can be advanced is the loop's own index,
; and everything downstream of it -- the read of keys[i], the hash, the mask,
; the table address -- is then recomputed on top. That is what makes the shape
; reachable without SCEV being able to say anything about the address at all.

; RUN: llvm-create-load-profile --output=%t.afdo --function=probe:2:400:10000
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-threshold=100 \
; RUN:     -S < %s | FileCheck %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

%struct.item = type { i64, i64, i64, i64 }

define i64 @probe(ptr noundef %tbl, ptr noundef %maskp, i64 noundef %hv) noinline !dbg !10 {
entry:
  %mask = load i64, ptr %maskp, align 8, !dbg !11
  %idx = and i64 %hv, %mask, !dbg !11
  %gep = getelementptr inbounds %struct.item, ptr %tbl, i64 %idx, i32 0, !dbg !12
  %v = load i64, ptr %gep, align 8, !dbg !12
  ret i64 %v
}

define i64 @query(ptr noundef %tbl, ptr noundef %maskp, ptr noundef %keys, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  br label %loop

loop:
  %i = phi i64 [ 0, %loop.ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %loop.ph ], [ %add, %loop ]
  %kgep = getelementptr inbounds i64, ptr %keys, i64 %i
  %key = load i64, ptr %kgep, align 8
  %h1 = mul i64 %key, -7046029254386353131
  %h2 = lshr i64 %h1, 29
  %h3 = xor i64 %h1, %h2
  %v = call i64 @probe(ptr %tbl, ptr %maskp, i64 %h3), !dbg !8
  %add = add nsw i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i64 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i64 %res
}

; The whole chain is rebuilt on the clamped advanced index: the caller's read of
; keys[], its hash, then the callee's mask and table address.
; CHECK-LABEL: define i64 @query
; CHECK: %safe_iv = select i1 %bound_check
; CHECK: %[[KG:.*]] = getelementptr i64, ptr %keys, i64 %safe_iv
; CHECK: %[[K:.*]] = load i64, ptr %[[KG]]
; CHECK: %[[H1:.*]] = mul i64 %[[K]], -7046029254386353131
; CHECK: %[[M:.*]] = load i64, ptr %maskp
; CHECK: %[[IDX:.*]] = and i64 %{{.*}}, %[[M]]
; CHECK: %[[G:.*]] = getelementptr %struct.item, ptr %tbl, i64 %[[IDX]], i32 0
; CHECK: call void @llvm.prefetch.p0(ptr %[[G]]

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "callee.c", directory: "/tmp")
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
