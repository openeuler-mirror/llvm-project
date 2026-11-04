# Exclude tests from libMLIR.so
add_mlir_library(MLIRBufferizationTestPasses
  TestTensorCopyInsertion.cpp
  TestTensorLikeAndBufferLike.cpp

  EXCLUDE_FROM_LIBMLIR

  LINK_LIBS PUBLIC
  MLIRTestDialect
)
mlir_target_link_libraries(MLIRBufferizationTestPasses PUBLIC
  MLIRBufferizationDialect
  MLIRBufferizationTransforms
  MLIRIR
  MLIRPass
)

target_include_directories(MLIRBufferizationTestPasses
  PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/../../Dialect/Test
  ${CMAKE_CURRENT_BINARY_DIR}/../../Dialect/Test
  )
