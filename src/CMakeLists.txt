
# Lean EVM pattern helpers used by both the EVM passes and the mlsub recovery.
# Kept separate so the type-recovery library can link them without pulling in
# the Solidity backend or Clang tooling.
add_library(notdec-evm-pattern-utils STATIC
	Passes/evm/storage/StorageAccessMatchers.cpp
	Passes/evm/support/MemoryBufferAnalysis.cpp
	Passes/evm/support/PatternHelpers.cpp
)

target_include_directories(notdec-evm-pattern-utils
	PUBLIC
	${PROJECT_SOURCE_DIR}/include
	${PROJECT_SOURCE_DIR}/include/notdec
	${PROJECT_SOURCE_DIR}/external/NotDec-llvm2c/include
)

target_link_libraries(notdec-evm-pattern-utils
	PUBLIC
	notdec_llvm_deps
	binarysub_lib
	notdec-backend-core
)

add_library(notdec-typerecovery STATIC
	# Type recovery itself.
	Passes/DangerousTypePatternScan.cpp
	Passes/FreePhiSplitPass.cpp
	Passes/WideConstStoreToMemsetPass.cpp
	# Memory-op cleanup the microsub2 pipeline runs before type recovery.
	Passes/MemsetStoreFuser.cpp
	Passes/SemanticNames.cpp
	TypeRecovery/LowTypeUtils.cpp
	TypeRecovery/NameBindings.cpp
	TypeRecovery/mlsub/HTypeDebug.cpp
	TypeRecovery/mlsub/HTypeNormalize.cpp
	TypeRecovery/mlsub/AllocatorBoundaryAnalysis.cpp
	TypeRecovery/mlsub/PolymorphicMarking.cpp
	TypeRecovery/mlsub/MergePolicyEval.cpp
	TypeRecovery/mlsub/MLsubReports.cpp
	TypeRecovery/mlsub/MLsubIRHelpers.cpp
	TypeRecovery/mlsub/MLsubSemanticInputs.cpp
	TypeRecovery/mlsub/MLsubPolicyConfig.cpp
	TypeRecovery/mlsub/PNDiffSupport.cpp
	TypeRecovery/mlsub/MLsubTiming.cpp
	TypeRecovery/mlsub/ConstraintsGenerator.cpp
	TypeRecovery/mlsub/ConstraintsGeneratorMergeList.cpp
	TypeRecovery/mlsub/ConstraintsGeneratorValueIndex.cpp
	TypeRecovery/mlsub/ConstraintsGeneratorFieldMerge.cpp
	TypeRecovery/mlsub/ConstraintsGeneratorMergeScope.cpp
	TypeRecovery/mlsub/ConstraintsGeneratorMerge.cpp
	TypeRecovery/mlsub/ConstraintsGeneratorCallSlotMerge.cpp
	TypeRecovery/mlsub/ConstraintsGeneratorStructSlotMerge.cpp
	TypeRecovery/mlsub/ConstraintsGeneratorSupport.cpp
	TypeRecovery/mlsub/MLsubRecovery.cpp
	TypeRecovery/mlsub/MLsubOverrides.cpp
	TypeRecovery/mlsub/MLsubPolyEvidence.cpp
	TypeRecovery/mlsub/MLsubTypeOutput.cpp
	TypeRecovery/mlsub/MLsubBottomUp.cpp
	TypeRecovery/mlsub/MLsubPrepareSCC.cpp
	TypeRecovery/mlsub/MLsubGenTypes.cpp
	TypeRecovery/mlsub/MLsubPolyMarking.cpp
	TypeRecovery/mlsub/MLsubVisitor.cpp
	TypeRecovery/mlsub/MLsubVisitorStorage.cpp
	TypeRecovery/mlsub/MLsubCheckpointConfig.cpp
	TypeRecovery/mlsub/MergeList.cpp
	TypeRecovery/mlsub/ValueSelector.cpp
	TypeRecovery/mlsub/MLsubCheckpointRead.cpp
	TypeRecovery/mlsub/MLsubCheckpointSupport.cpp
	TypeRecovery/mlsub/MLsubCheckpointWrite.cpp
	Utils/WorkDir.cpp
	Utils/Files.cpp
)

target_include_directories(notdec-typerecovery
	PUBLIC
	${PROJECT_SOURCE_DIR}/include
	${PROJECT_SOURCE_DIR}/include/notdec
	${PROJECT_SOURCE_DIR}/external/NotDec-llvm2c/include
)

set(NOTDEC_MLSUB_BUILTIN_SUMMARIES_SOURCE
	"${PROJECT_SOURCE_DIR}/resources/mlsub_builtin_summaries.json"
)
set(NOTDEC_MLSUB_BUILTIN_SUMMARIES_BUILD_DIR
	"${PROJECT_BINARY_DIR}/share/notdec"
)
set(NOTDEC_MLSUB_BUILTIN_SUMMARIES_BUILD
	"${NOTDEC_MLSUB_BUILTIN_SUMMARIES_BUILD_DIR}/mlsub_builtin_summaries.json"
)
file(MAKE_DIRECTORY "${NOTDEC_MLSUB_BUILTIN_SUMMARIES_BUILD_DIR}")
configure_file(
	"${NOTDEC_MLSUB_BUILTIN_SUMMARIES_SOURCE}"
	"${NOTDEC_MLSUB_BUILTIN_SUMMARIES_BUILD}"
	COPYONLY
)
target_compile_definitions(notdec-typerecovery
	PRIVATE
	NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH="${NOTDEC_MLSUB_BUILTIN_SUMMARIES_BUILD}"
)

if (NOT TARGET notdec-backend-core)
	message(FATAL_ERROR
		"notdec-typerecovery requires the lightweight notdec-backend-core "
		"target (build with NOTDEC_ENABLE_LLVM2C=ON).")
endif()

target_link_libraries(notdec-typerecovery
	PUBLIC
	notdec_llvm_deps
	binarysub_lib
	notdec-backend-core
	notdec-evm-pattern-utils
)

add_library(notdec-core STATIC
	# source files that are common to all frontend
	Passes/PassManager.cpp
	Passes/StackPointerFinder.cpp
	Passes/LinearAllocationRecovery.cpp
	Passes/MemOpMatcher.cpp
	Passes/ReorderBlocks.cpp
	Passes/AllocAnnotator.cpp
	Passes/UndoInstCombine.cpp
	Passes/output/DecodeOutput.cpp
	# EVM passes, grouped by the IR fact they recover.
	Passes/evm/abi/AbiDecodeResultPass.cpp
	Passes/evm/abi/AbiDecoderHelperRenamePass.cpp
	Passes/evm/abi/AbiParamRecoveryPass.cpp
	Passes/evm/abi/AbiReturnPass.cpp
	Passes/evm/abi/EvmCalldataAccessPass.cpp
	Passes/evm/abi/EvmCalldataViewCleanupPass.cpp
	Passes/evm/abi/EvmHelperInliningPass.cpp
	Passes/evm/abi/EvmYulFunctionSummaryPass.cpp
	Passes/evm/entry/EventLogPass.cpp
	Passes/evm/entry/SelectorEntryMatchers.cpp
	Passes/evm/entry/SelectorEntryOutliningPass.cpp
	Passes/evm/guard/CheckedBoundsMatchers.cpp
	Passes/evm/guard/CheckedBoundsArithmeticMatchers.cpp
	Passes/evm/guard/CheckedBoundsSignedMatchers.cpp
	Passes/evm/guard/CheckedBoundsArrayMatchers.cpp
	Passes/evm/guard/CheckedBoundsAllocationMatchers.cpp
	Passes/evm/guard/CheckedBoundsPass.cpp
	Passes/evm/guard/PayabilityGuardMatchers.cpp
	Passes/evm/guard/PayabilityGuardPass.cpp
	Passes/evm/guard/SolidityRevertPass.cpp
	Passes/evm/storage/EvmStorageHighLevelRewritePass.cpp
	Passes/evm/storage/StorageBytesRewrite.cpp
	Passes/evm/storage/StoragePackedRewrite.cpp
	Passes/evm/storage/StorageRewriteSupport.cpp
	Passes/evm/support/HTypeBufferView.cpp
	Passes/evm/support/HTypeStoreEvidence.cpp
	Passes/evm/support/PublicEntryConstants.cpp
)

# 主项目源码里有一部分类型恢复和 pass 逻辑直接复用了 llvm2c 的头文件类型，
# 即使暂时不构建 llvm2c 库，编这些源文件时也仍然需要头文件可见。
target_include_directories(notdec-core
	PUBLIC
	${PROJECT_SOURCE_DIR}/external/NotDec-llvm2c/include
)

# include直接在外部设置了src目录。

if (NOTDEC_ENABLE_WASM)
	target_link_libraries(notdec-core
		PUBLIC
		notdec-wasm2llvm
	)
endif()

if (NOTDEC_ENABLE_LLVM2C)
	# target_sources(notdec-core PRIVATE
	# 	backend/main.cpp
	# )
	target_link_libraries(notdec-core
		PUBLIC
		notdec-llvm2c
		notdec-backend-solidity
	)
endif()

target_link_libraries(notdec-core
	PUBLIC
	notdec-typerecovery
	notdec_llvm_deps
	binarysub_lib
)

# 添加可执行文件

add_executable(notdec
	main.cpp
	cli/InputLoader.cpp
	cli/Options.cpp
	cli/OptionsValidation.cpp
	cli/OutputWriter.cpp
	cli/SemanticConfig.cpp
)

# target_compile_features(bin2pat PUBLIC cxx_std_17)

target_link_libraries(notdec
	notdec-core
)

set_target_properties(notdec
	PROPERTIES
		OUTPUT_NAME "notdec"
)

install(TARGETS notdec DESTINATION ${CMAKE_RUNTIME_OUTPUT_DIRECTORY})

if(NOTDEC_ENABLE_RETDEC_LLVMIR2HLL)
	# # remove -fno-rtti
	# string(REPLACE " -fno-rtti" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
	# add_subdirectory(backend/retdec-llvmir2hll)
	# set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-rtti")
	# # enable retdec interface in notdec-core
	# target_compile_definitions(notdec-core PUBLIC ENABLE_RETDEC_LLVMIR2HLL)
endif()
