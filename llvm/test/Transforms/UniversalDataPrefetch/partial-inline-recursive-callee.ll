; shouldPartialInline() refused any callee that called itself anywhere in its
; body. What is cloned into the caller is not the body but the address slice,
; and a self-call in a branch the slice never reaches has nothing to do with
; it -- 2026-09-20-partial-inline-recursion-scope-design.md. This was the
; single gate that left 531.deepsjeng_r with zero prefetches.
;
; @probe_rec recurses below the load; its slice is one GEP on two arguments.
; @probe_self recurses to compute the index, so the self-call IS the slice,
; and the slice analysis's own call check refuses it whatever the option says.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=probe_rec:2:400:10000 \
; RUN:     --function=probe_self:7:400:10000

; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-recursive=false \
; RUN:     -prefetch-verbose-dump -disable-output < %s 2>&1 \
; RUN:   | FileCheck --check-prefix=OFF --implicit-check-not='[Prefetch] placed' %s
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-recursive=true \
; RUN:     -prefetch-verbose-dump -disable-output < %s 2>&1 \
; RUN:   | FileCheck --check-prefix=ON --implicit-check-not=reason=Inline@ %s
; RUN: opt -passes='universal-prefetch-annotate,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-partial-inline-recursive=true -S < %s \
; RUN:   | FileCheck --check-prefix=IR %s

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

; t[pos] is read on every call; the recursion is below it and off the slice.
define i64 @probe_rec(ptr noundef %t, i64 noundef %pos, i64 noundef %depth) noinline !dbg !10 {
entry:
  %gep = getelementptr inbounds i64, ptr %t, i64 %pos, !dbg !12
  %v = load i64, ptr %gep, align 8, !dbg !12
  %more = icmp sgt i64 %depth, 0
  br i1 %more, label %again, label %done
again:
  %d1 = sub nsw i64 %depth, 1
  %r = call i64 @probe_rec(ptr %t, i64 %v, i64 %d1), !dbg !13
  br label %done
done:
  %res = phi i64 [ %v, %entry ], [ %r, %again ]
  ret i64 %res
}

; The index is the self-call's result on the recursive path, so the slice
; contains the call. The load still post-dominates entry, so nothing but the
; call check can refuse it.
define i64 @probe_self(ptr noundef %t, i64 noundef %pos, i64 noundef %depth) noinline !dbg !20 {
entry:
  %more = icmp sgt i64 %depth, 0
  br i1 %more, label %again, label %base
again:
  %d1 = sub nsw i64 %depth, 1
  %k = call i64 @probe_self(ptr %t, i64 %pos, i64 %d1), !dbg !21
  br label %base
base:
  %idx = phi i64 [ %pos, %entry ], [ %k, %again ]
  %gep = getelementptr inbounds i64, ptr %t, i64 %idx, !dbg !22
  %v = load i64, ptr %gep, align 8, !dbg !22
  ret i64 %v
}

; IR-LABEL: define i64 @q_rec(
; IR: call void @llvm.prefetch
define i64 @q_rec(ptr noundef %t, ptr noundef %idx, i64 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %ph, label %exit
ph:
  br label %loop
loop:
  %i = phi i64 [ 0, %ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %ph ], [ %add, %loop ]
  %g = getelementptr inbounds i64, ptr %idx, i64 %i
  %p = load i64, ptr %g, align 8
  %v = call i64 @probe_rec(ptr %t, i64 %p, i64 4), !dbg !8
  %add = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  %res = phi i64 [ 0, %entry ], [ %add, %loop ]
  ret i64 %res
}

; IR-LABEL: define i64 @q_self(
; IR-NOT: call void @llvm.prefetch
define i64 @q_self(ptr noundef %t, ptr noundef %idx, i64 noundef %n) !dbg !14 {
entry:
  %cmp = icmp sgt i64 %n, 0
  br i1 %cmp, label %ph, label %exit
ph:
  br label %loop
loop:
  %i = phi i64 [ 0, %ph ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %ph ], [ %add, %loop ]
  %g = getelementptr inbounds i64, ptr %idx, i64 %i
  %p = load i64, ptr %g, align 8
  %v = call i64 @probe_self(ptr %t, i64 %p, i64 4), !dbg !18
  %add = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  %res = phi i64 [ 0, %entry ], [ %add, %loop ]
  ret i64 %res
}

; Off: both are refused by the whole-body scan, before either slice is seen --
; the chain-layer candidate inside each callee reaches the same scan. Nothing
; is placed anywhere, which the OFF run's --implicit-check-not asserts over the
; whole dump rather than only past the last match here.
; OFF-DAG: [Prefetch] rejected in q_rec for {{.*}} reason=Inline@{{[0-9]+}}
; OFF-DAG: [Prefetch] rejected in q_self for {{.*}} reason=Inline@{{[0-9]+}}

; On: the recursion below the load is nobody's concern and q_rec is placed;
; the recursion in the slice is refused by the slice, not by the scan, and the
; ON run's --implicit-check-not asserts the scan refuses nothing at all.
; ON-DAG: [Prefetch] placed in q_rec
; ON-DAG: [Prefetch] rejected in q_self for {{.*}} reason=Slice@{{[0-9]+}}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "t.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "q_rec", scope: !1, file: !1, line: 10, type: !5, scopeLine: 10, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 13, column: 12, scope: !4)
!10 = distinct !DISubprogram(name: "probe_rec", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!12 = !DILocation(line: 3, column: 12, scope: !10)
; The self-calls need locations of their own or the verifier drops the module's
; debug info wholesale and no profile key matches anything.
!13 = !DILocation(line: 5, column: 12, scope: !10)
!14 = distinct !DISubprogram(name: "q_self", scope: !1, file: !1, line: 30, type: !5, scopeLine: 30, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!18 = !DILocation(line: 33, column: 12, scope: !14)
!20 = distinct !DISubprogram(name: "probe_self", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!21 = !DILocation(line: 24, column: 12, scope: !20)
!22 = !DILocation(line: 27, column: 12, scope: !20)
