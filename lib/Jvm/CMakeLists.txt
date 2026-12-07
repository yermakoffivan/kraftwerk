add_library(KraftwerkJvm STATIC
  ClassFile.cpp
  JarLoader.cpp
  Bytecode.cpp
)

target_link_libraries(KraftwerkJvm PUBLIC
  KraftwerkDex
  LLVMSupport
)
