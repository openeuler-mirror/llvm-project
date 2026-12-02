; A callee whose address PHI merges two of its pointer arguments, called from a
; loop that passes a null constant for one of them. The prefetcher issues one
; prefetch per arm of that merge; the arm standing for the null argument names
; no address the callee ever reads, because the callee reaches the load only
; where the merged pointer is non-null. Prefetching it would touch a fixed low
; address on every iteration.
;
; RUN: llvm-create-load-profile --output=%t.afdo --function=elt_ior:5:400:100000
; RUN: opt -mtriple=aarch64-unknown-linux-gnu \
; RUN:     -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-use-ring-buffer=false \
; RUN:     -prefetch-max-miss-density=0 -prefetch-min-latency=15 \
; RUN:     -prefetch-use-non-faulting-loads=false -S < %s | FileCheck %s

; The live arm still gets its prefetch, and nothing in the loop is addressed off
; the null the caller passes.
; CHECK-LABEL: define i64 @ior_into
; CHECK: loop:
; CHECK-NOT: getelementptr i8, ptr null
; CHECK: %[[ADDR:.*]] = getelementptr i8, ptr %p, i64 16
; CHECK-NEXT: call void @llvm.prefetch.p0(ptr %[[ADDR]]
; CHECK-NOT: getelementptr i8, ptr null
; CHECK: call i64 @elt_ior

define internal i64 @elt_ior(ptr %a, ptr %b, i1 %pick) !dbg !10 {
entry:
  br i1 %pick, label %arm.a, label %arm.b

arm.a:
  br label %join

arm.b:
  br label %join

join:
  %src = phi ptr [ %a, %arm.a ], [ %b, %arm.b ]
  %isnull = icmp eq ptr %src, null
  br i1 %isnull, label %ret.zero, label %body

body:
  %bits = getelementptr inbounds i8, ptr %src, i64 16
  %v = load i64, ptr %bits, align 8, !dbg !13
  ret i64 %v

ret.zero:
  ret i64 0
}

define i64 @ior_into(ptr %a, ptr %b, i1 %pick) !dbg !14 {
entry:
  %empty = icmp eq ptr %b, null
  br i1 %empty, label %exit, label %loop

loop:
  %p = phi ptr [ %b, %entry ], [ %next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %sum, %loop ]
  %r = call i64 @elt_ior(ptr null, ptr %p, i1 %pick), !dbg !15
  %sum = add i64 %acc, %r
  %next = load ptr, ptr %p, align 8
  %done = icmp eq ptr %next, null
  br i1 %done, label %done.exit, label %loop

done.exit:
  br label %exit

exit:
  %res = phi i64 [ 0, %entry ], [ %sum, %done.exit ]
  ret i64 %res
}

!llvm.module.flags = !{!0, !1}
!llvm.dbg.cu = !{!2}

!0 = !{i32 7, !"Dwarf Version", i32 5}
!1 = !{i32 2, !"Debug Info Version", i32 3}
!2 = distinct !DICompileUnit(language: DW_LANG_C11, file: !3, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: FullDebug, splitDebugInlining: false, nameTableKind: None)
!3 = !DIFile(filename: "nullarm.c", directory: "/tmp")
!4 = !DISubroutineType(types: !5)
!5 = !{!6}
!6 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!10 = distinct !DISubprogram(name: "elt_ior", scope: !3, file: !3, line: 10, type: !4, scopeLine: 10, flags: DIFlagPrototyped, spFlags: DISPFlagLocalToUnit | DISPFlagDefinition | DISPFlagOptimized, unit: !2)
!13 = !DILocation(line: 15, column: 11, scope: !10)
!14 = distinct !DISubprogram(name: "ior_into", scope: !3, file: !3, line: 30, type: !4, scopeLine: 30, flags: DIFlagPrototyped, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !2)
!15 = !DILocation(line: 34, column: 5, scope: !14)
