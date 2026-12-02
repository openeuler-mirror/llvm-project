; Reading the load profile must not change how the execution profile is read.
;
; FunctionSamples keeps process-wide flags describing "the" sample profile,
; and every SampleProfileReader used to write them. One of them,
; HasUniqSuffix, decides whether an IR name keeps its ".__uniq." suffix when
; it is looked up under the "selected" suffix-elision policy, which is what
; -funique-internal-linkage-names gives every function. A load profile with no
; ".__uniq." name set it to false, and the sample loader -- under ThinLTO, in
; another backend thread at any moment -- then stripped @foo.__uniq.1 to
; "foo", missed the execution profile's "foo.__uniq.1", and left the function
; without a profile. The text reader does not write the flag, so here the
; load profile's value is what the loader sees.
;
; The load profile is now read without touching the flags.

; RUN: rm -rf %t && split-file %s %t
; RUN: llvm-create-load-profile --output=%t/load.afdo --function=bar:1:400:10000
; RUN: opt -passes=sample-profile -sample-profile-file=%t/exec.prof \
; RUN:     -S %t/foo.ll | FileCheck %s
; RUN: opt -passes='universal-prefetch-annotate,sample-profile' \
; RUN:     -prefetch-profile-file=%t/load.afdo -sample-profile-file=%t/exec.prof \
; RUN:     -S %t/foo.ll | FileCheck %s

; CHECK: define i64 @foo.__uniq.1(ptr %p) #0 !dbg !{{[0-9]+}} !prof [[PROF:![0-9]+]]
; CHECK: [[PROF]] = !{!"function_entry_count", i64 11}

;--- exec.prof
foo.__uniq.1:1000:10
 1: 100
;--- foo.ll
target triple = "aarch64-unknown-linux-gnu"

define i64 @foo.__uniq.1(ptr %p) #0 !dbg !4 {
entry:
  %v = load i64, ptr %p, align 8, !dbg !7
  ret i64 %v, !dbg !7
}

attributes #0 = { "use-sample-profile" "sample-profile-suffix-elision-policy"="selected" }

!llvm.dbg.cu = !{!0}
!llvm.module.flags = !{!2, !3}

!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: "clang", isOptimized: true, runtimeVersion: 0, emissionKind: LineTablesOnly)
!1 = !DIFile(filename: "foo.c", directory: "/tmp")
!2 = !{i32 7, !"Dwarf Version", i32 5}
!3 = !{i32 2, !"Debug Info Version", i32 3}
!4 = distinct !DISubprogram(name: "foo", linkageName: "foo.__uniq.1", scope: !1, file: !1, line: 1, type: !5, scopeLine: 1, spFlags: DISPFlagDefinition | DISPFlagOptimized, unit: !0)
!5 = !DISubroutineType(types: !6)
!6 = !{null}
!7 = !DILocation(line: 2, column: 3, scope: !4)
