; Reaching a load's profile means naming its position in the function it was
; written in and walking the inline stack that reached it, and every step of
; that is keyed on line offsets and discriminators that the profile has to have
; named the same way. Done per consumer, per function, that is one more place
; for the keys to disagree and a profile read for every function in the module.
;
; The annotation pass does it once, for the whole module, and writes the answer
; onto the load as !load_prof. The prefetcher then reads the metadata and never
; looks at a debug location or a profile file at all.

; RUN: llvm-create-load-profile --output=%t.afdo \
; RUN:     --function=scan:3:400:10000:600:3:2500
; RUN: opt -passes=universal-prefetch-annotate -prefetch-profile-file=%t.afdo \
; RUN:     -S < %s | FileCheck %s --check-prefix=ANNOTATE

; The metadata is the profile entry's fields in order: count, average latency,
; maximum latency, the per-level sample counts, and the TLB walk count.
; ANNOTATE: %v = load i64, ptr %gep, align 8, !dbg ![[#]], !load_prof ![[MD:[0-9]+]]
; ANNOTATE: ![[MD]] = !{i64 10000, i64 400, i64 600, i64 0, i64 0, i64 0, i64 10000, i64 0, i64 2500}

; Nothing but the metadata is needed to prefetch: no profile file, no debug
; locations that the profile has to agree with.
; RUN: opt -passes=universal-prefetch-annotate -prefetch-profile-file=%t.afdo -S < %s \
; RUN:   | opt -mtriple=aarch64-unknown-linux-gnu -mcpu=hip09 \
; RUN:         -passes=universal-data-prefetch -prefetch-max-miss-density=0 -S \
; RUN:   | FileCheck %s --check-prefix=PREFETCH

; PREFETCH: call void @llvm.prefetch

; And without the annotation pass there is no profile for the prefetcher to
; read, however well the profile file names this load.
; RUN: opt -mtriple=aarch64-unknown-linux-gnu -mcpu=hip09 \
; RUN:     -passes=universal-data-prefetch -prefetch-profile-file=%t.afdo \
; RUN:     -prefetch-max-miss-density=0 -S < %s | FileCheck %s --check-prefix=BARE

; BARE-NOT: call void @llvm.prefetch

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i64 @scan(ptr noundef %a, i64 noundef %n) !dbg !4 {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i64 [ 0, %entry ], [ %acc.next, %loop ]
  %off = shl nsw i64 %i, 6
  %gep = getelementptr inbounds i64, ptr %a, i64 %off, !dbg !9
  %v = load i64, ptr %gep, align 8, !dbg !9
  %f1 = mul i64 %v, 3
  %f2 = add i64 %f1, 7
  %f3 = mul i64 %f2, 3
  %f4 = add i64 %f3, 7
  %f5 = mul i64 %f4, 3
  %f6 = add i64 %f5, 7
  %f7 = mul i64 %f6, 3
  %f8 = add i64 %f7, 7
  %acc.next = add i64 %acc, %f8
  %i.next = add nuw nsw i64 %i, 1
  %ec = icmp slt i64 %i.next, %n
  br i1 %ec, label %loop, label %exit

exit:
  ret i64 %acc.next
}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "scan.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "scan", scope: !1, file: !1, line: 20, type: !5, scopeLine: 20, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "long", size: 64, encoding: DW_ATE_signed)
!9 = !DILocation(line: 23, column: 12, scope: !4)
