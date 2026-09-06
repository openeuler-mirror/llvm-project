; The portable intrinsic ties the stream bit to locality zero and locality zero
; to L1, so it can ask for pldl1strm and for nothing else in the strm family.
; Where the line should be dropped but staged in L2 rather than L1, the AArch64
; intrinsic is the only way to say so, and naming a level is what selects it.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=from_memory:3:400:10000:600:0/0/0/10000/0
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-aarch64-streaming-level=1 \
; RUN:     -S < %s | FileCheck %s
;
; And that it is an instruction, not just an intrinsic call.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-aarch64-streaming-level=1 \
; RUN:     -S < %s | llc -mtriple=aarch64-unknown-linux-gnu -o - \
; RUN:     | FileCheck %s --check-prefix=ASM
;
; A named level says where a dropped line is staged, not that lines should be
; dropped. With the streaming hint off this load is keeping its line, so there
; is nothing for the level to place and the portable intrinsic still serves.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-aarch64-streaming-level=1 \
; RUN:     -prefetch-use-streaming-hint=false \
; RUN:     -S < %s | FileCheck %s --check-prefix=KEEP
;
; A level the intrinsic cannot carry is refused, not passed through: the
; verifier accepts 0-3 for its target argument, so 4 would have built a module
; the pass's own output could not survive. Refusing leaves the portable
; intrinsic, which still drops the line -- into L1 rather than the level asked
; for -- and says once why.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-aarch64-streaming-level=4 \
; RUN:     -S < %s 2>/dev/null | FileCheck %s --check-prefix=BADLEVEL
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-aarch64-streaming-level=4 \
; RUN:     -S < %s 2>&1 >/dev/null | FileCheck %s --check-prefix=BADLEVEL-WARN
;
; Below -1 is equally not a level. -1 alone means "unset" and passes silently.
; RUN: opt -passes='universal-prefetch-annotate,loop-simplify,universal-data-prefetch' \
; RUN:     -prefetch-profile-file=%t.afdo -prefetch-max-miss-density=0 \
; RUN:     -prefetch-preloop-count=0 -prefetch-aarch64-streaming-level=-2 \
; RUN:     -S < %s 2>&1 >/dev/null | FileCheck %s --check-prefix=NEGLEVEL-WARN

target triple = "aarch64-unknown-linux-gnu"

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

; ptr, write=0, level=1 (L2), stream=1, isdata=1
; CHECK-LABEL: define i64 @from_memory
; CHECK: call void @llvm.aarch64.prefetch(ptr %{{[^,]*}}, i32 0, i32 1, i32 1, i32 1)
; One intrinsic or the other, never both.
; CHECK-NOT: llvm.prefetch.p0

; ASM-LABEL: from_memory:
; ASM: prfm{{u?}} pldl2strm

; The option is set and the target is AArch64; only the dropped-line condition
; is missing, and that alone must keep the prefetch on the portable path.
; KEEP-LABEL: define i64 @from_memory
; KEEP: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 3, i32 1)
; KEEP-NOT: llvm.aarch64.prefetch

; Still dropping the line, just no longer choosing where it lands.
; BADLEVEL-LABEL: define i64 @from_memory
; BADLEVEL: call void @llvm.prefetch.p0(ptr %{{[^,]*}}, i32 0, i32 0, i32 1)
; BADLEVEL-NOT: llvm.aarch64.prefetch

; BADLEVEL-WARN: warning: -prefetch-aarch64-streaming-level=4 names no cache level
; NEGLEVEL-WARN: warning: -prefetch-aarch64-streaming-level=-2 names no cache level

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
