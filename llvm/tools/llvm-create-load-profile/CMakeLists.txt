set(LLVM_LINK_COMPONENTS
  ProfileData
  Support
  Core
  )

add_llvm_tool(llvm-create-load-profile
  CreateLoadProfile.cpp
  )
