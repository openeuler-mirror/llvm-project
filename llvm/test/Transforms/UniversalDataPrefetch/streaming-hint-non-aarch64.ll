; llvm.aarch64.prefetch is the only way to stage a dropped line anywhere but L1,
; and it exists on exactly one target. -prefetch-aarch64-streaming-level says so
; in its own description; this is the test that holds it to that. Three things
; have to be true together before the target intrinsic is reached -- the line is
; being dropped, a level was named, and the target is AArch64 -- and the other
; streaming tests are all AArch64, so the third is the one nothing else pins.
; Reordering the guard so the triple is not consulted would put an AArch64
; intrinsic in an x86 module and every other test would still pass.
;
; The directory's lit.local.cfg requires AArch64 among the built targets, which
; this file inherits. That costs nothing: the pass runs on IR and reads the
; triple as a string, so no X86 backend is needed to compile the module here,
; and requiring one target to test another's absence would be the stranger
; arrangement.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=from_memory:3:400:10000:600:0/0/0/10000/0
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-aarch64-streaming-level=1 \
; RUN:     -S < %s | FileCheck %s

target triple = "x86_64-unknown-linux-gnu"

define i64 @from_memory(ptr noundef %a, i64 noundef %n) !dbg !4 {
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %g = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !8
  %v = load i64, ptr %g, align 8, !dbg !8
  %acc.next = add i64 %acc, %v
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit
exit:
  ret i64 %acc.next
}

; The line is still dropped -- that judgement is about the profile, not about
; the target -- so locality is zero. Only the placement is unavailable.
; CHECK-LABEL: define i64 @from_memory
; CHECK: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 0, i32 1)
; CHECK-NOT: llvm.aarch64.prefetch

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}
!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "streaming.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "from_memory", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, spFlags: DISPFlagDefinition, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!8 = !DILocation(line: 4, column: 12, scope: !4)
