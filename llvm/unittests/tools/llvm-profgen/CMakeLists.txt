set(LLVM_LINK_COMPONENTS
  Support
  )

# PerfDataFileReader and the SPE decoder are compiled into llvm-profgen itself
# rather than a library, so the test builds them a second time.
add_llvm_unittest(LLVMProfgenTests
    ContextCompressionTest.cpp
    PerfDataFileReaderTest.cpp
    ../../../tools/llvm-profgen/PerfDataFileReader.cpp
    ../../../tools/llvm-profgen/ArmSPEPktDecoder.cpp
  )

target_link_libraries(LLVMProfgenTests PRIVATE LLVMTestingSupport)

add_dependencies(LLVMProfgenTests intrinsics_gen)
