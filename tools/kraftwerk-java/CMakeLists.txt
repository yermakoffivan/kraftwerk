add_llvm_executable(kraftwerk-java kraftwerk-java.cpp)
llvm_update_compile_flags(kraftwerk-java)
target_link_libraries(kraftwerk-java PRIVATE
  KraftwerkJvm
  KraftwerkJvmTarget
  KraftwerkDalvik
  KraftwerkJIRToC
  MLIRIR
  )
