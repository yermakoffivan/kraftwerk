add_mlir_library(KraftwerkJvmTarget
  LiftJvm.cpp
  JvmProgram.cpp

  LINK_LIBS PUBLIC
  KraftwerkJvm
  KraftwerkDalvik
  KraftwerkJIR
  MLIRArithDialect
  MLIRControlFlowDialect
  MLIRFuncDialect
  MLIRIR
  MLIRPass
  MLIRTransforms
)

if(KRAFTWERK_HAVE_SIMBA)
  target_link_libraries(KraftwerkJvmTarget PUBLIC KraftwerkMBA)
endif()
