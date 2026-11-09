; The prefetcher reads its load profile from -prefetch-profile-file and from
; nowhere else. It used to fall back to the file given to -fprofile-sample-use
; when that option was unset, which put one file in two roles: the load profile
; then also went to SampleProfileLoader, whose execution counts it does not
; carry -- the head and body samples it holds are SPE sample counts, written so
; that the reader has a function to attach the load entries to -- and a real
; AutoFDO or CSSPGO profile could no longer be given beside it.
;
; The sample profile here is the load profile itself, which is what the
; fallback made of it. It must reach SampleProfileLoader and nothing else, so no
; prefetch is placed, and a warning says where the prefetcher's profile goes.
;
; With both options set, the hot-site gate is turned off: this file still gives
; the module a profile summary, but carries no execution counts to judge by.

; RUN: llvm-create-load-profile --output=%t.afdo --function=indirect:3:400:10000
; RUN: opt --thinlto-bc %s -o %t.bc

; RUN: llvm-lto2 run %t.bc -o %t.sample -r %t.bc,indirect,px \
; RUN:     --thinlto-threads=1 --filetype=asm \
; RUN:     --lto-sample-profile-file=%t.afdo \
; RUN:     -enable-universal-prefetcher \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 2>&1 \
; RUN:   | FileCheck %s --check-prefix=WARN
; RUN: FileCheck %s --check-prefix=SAMPLE < %t.sample.1

; RUN: llvm-lto2 run %t.bc -o %t.both -r %t.bc,indirect,px \
; RUN:     --thinlto-threads=1 --filetype=asm \
; RUN:     --lto-sample-profile-file=%t.afdo -prefetch-profile-file=%t.afdo \
; RUN:     -enable-universal-prefetcher -prefetch-hot-site-percentile=0 \
; RUN:     -prefetch-use-ring-buffer=false -prefetch-max-miss-density=0 2>&1 \
; RUN:   | FileCheck %s --check-prefix=NOWARN --allow-empty
; RUN: FileCheck %s --check-prefix=BOTH < %t.both.1

; WARN: warning: {{.*}}-enable-universal-prefetcher is set but -prefetch-profile-file is not
; NOWARN-NOT: warning:

; SAMPLE-LABEL: indirect:
; SAMPLE-NOT: prf

; BOTH-LABEL: indirect:
; BOTH: prf{{u?}}m

target datalayout = "e-m:e-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128"
target triple = "aarch64-unknown-linux-gnu"

define i32 @indirect(ptr noundef %a, ptr noundef %b, i32 noundef %n) !dbg !4 {
entry:
  %cmp = icmp sgt i32 %n, 0
  br i1 %cmp, label %loop.ph, label %exit

loop.ph:
  %n.ext = zext i32 %n to i64
  br label %loop

loop:
  %iv = phi i64 [ 0, %loop.ph ], [ %iv.next, %loop ]
  %sum = phi i32 [ 0, %loop.ph ], [ %add, %loop ]
  %a.gep = getelementptr inbounds i32, ptr %a, i64 %iv, !dbg !8
  %idx = load i32, ptr %a.gep, align 4, !dbg !8
  %idx.ext = sext i32 %idx to i64, !dbg !9
  %b.gep = getelementptr inbounds i32, ptr %b, i64 %idx.ext, !dbg !9
  %val = load i32, ptr %b.gep, align 4, !dbg !9
  %add = add nsw i32 %sum, %val, !dbg !9
  %iv.next = add nuw nsw i64 %iv, 1
  %exitcond = icmp slt i64 %iv.next, %n.ext
  br i1 %exitcond, label %loop, label %exit.loopexit

exit.loopexit:
  br label %exit

exit:
  %res = phi i32 [ 0, %entry ], [ %add, %exit.loopexit ]
  ret i32 %res
}

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly, splitDebugInlining: false, nameTableKind: None)
!1 = !DIFile(filename: "indirect.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "indirect", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, flags: DIFlagPrototyped | DIFlagAllCallsDescribed, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{!7}
!7 = !DIBasicType(name: "int", size: 32, encoding: DW_ATE_signed)
!8 = !DILocation(line: 3, column: 12, scope: !4)
!9 = !DILocation(line: 4, column: 12, scope: !4)
