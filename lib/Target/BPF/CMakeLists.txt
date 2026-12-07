add_mlir_library(KraftwerkBPF
  Decoder.cpp
  Helpers.cpp
  Lifter.cpp
  BTF.cpp

  LINK_LIBS PUBLIC
  KraftwerkMach
  KraftwerkSupport
  KraftwerkTargetCommon
  MLIRArithDialect
  MLIRControlFlowDialect
  MLIRFuncDialect
  MLIRLLVMDialect
  )
