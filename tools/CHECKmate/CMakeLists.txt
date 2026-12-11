set(LLVM_LINK_COMPONENTS Support)
add_llvm_executable(
  CHECKmate

  CHECKmate.cpp
  CheckFile.cpp
  Matcher.cpp
  Pattern.cpp
  Update.cpp
)
