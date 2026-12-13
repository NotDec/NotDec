find_package(Python3 COMPONENTS Interpreter REQUIRED)

# Optional solc binary for the EVM solidity source suite.  The default build
# does not invoke solc; set this to compile-check every generated .sol.
set(NOTDEC_SOLC "" CACHE FILEPATH "Optional solc binary for EVM Solidity compile checks")

function(add_type_recovery_suite test_name manifest_relpath)
	add_test(
		NAME ${test_name}
		COMMAND
			${Python3_EXECUTABLE}
			${CMAKE_CURRENT_SOURCE_DIR}/run_type_recovery_suite.py
			--binary
			$<TARGET_FILE:notdec>
			--manifest
			${CMAKE_CURRENT_SOURCE_DIR}/${manifest_relpath}
			--project-root
			${PROJECT_SOURCE_DIR}
			--workdir
			${CMAKE_CURRENT_BINARY_DIR}/artifacts/${test_name}
	)
endfunction()

function(add_lifting_suite test_name manifest_relpath)
	add_test(
		NAME ${test_name}
		COMMAND
			${Python3_EXECUTABLE}
			${CMAKE_CURRENT_SOURCE_DIR}/run_lifting_suite.py
			--binary
			$<TARGET_FILE:notdec>
			--manifest
			${CMAKE_CURRENT_SOURCE_DIR}/${manifest_relpath}
			--project-root
			${PROJECT_SOURCE_DIR}
			--workdir
			${CMAKE_CURRENT_BINARY_DIR}/artifacts/${test_name}
	)
endfunction()

# The default shape: the pre-type-recovery inliner expands the calldata chains,
# so site-count markers compare as lower bounds and the per-case "inline"
# overrides carry the expectations that legitimately differ.
function(add_evm_solidity_patterns_suite test_name manifest_relpath)
	add_test(
		NAME ${test_name}
		COMMAND
			${Python3_EXECUTABLE}
			${CMAKE_CURRENT_SOURCE_DIR}/run_evm_solidity_patterns_suite.py
			--binary
			$<TARGET_FILE:notdec>
			--manifest
			${CMAKE_CURRENT_SOURCE_DIR}/${manifest_relpath}
			--project-root
			${PROJECT_SOURCE_DIR}
			--inline
			--workdir
			${CMAKE_CURRENT_BINARY_DIR}/artifacts/${test_name}
	)
endfunction()

function(add_evm_solidity_rewrite_suite test_name manifest_relpath)
	add_test(
		NAME ${test_name}
		COMMAND
			${Python3_EXECUTABLE}
			${CMAKE_CURRENT_SOURCE_DIR}/run_evm_solidity_rewrite_suite.py
			--binary
			$<TARGET_FILE:notdec>
			--manifest
			${CMAKE_CURRENT_SOURCE_DIR}/${manifest_relpath}
			--project-root
			${PROJECT_SOURCE_DIR}
			--workdir
			${CMAKE_CURRENT_BINARY_DIR}/artifacts/${test_name}
	)
endfunction()

function(add_evm_solidity_source_suite test_name manifest_relpath)
	set(solc_args "")
	if(NOTDEC_SOLC)
		list(APPEND solc_args --solc "${NOTDEC_SOLC}")
	endif()
	add_test(
		NAME ${test_name}
		COMMAND
			${Python3_EXECUTABLE}
			${CMAKE_CURRENT_SOURCE_DIR}/run_evm_solidity_source_suite.py
			--binary
			$<TARGET_FILE:notdec>
			--manifest
			${CMAKE_CURRENT_SOURCE_DIR}/${manifest_relpath}
			--project-root
			${PROJECT_SOURCE_DIR}
			--workdir
			${CMAKE_CURRENT_BINARY_DIR}/artifacts/${test_name}
			${solc_args}
	)
endfunction()

# Whole-corpus Solidity compile + metric budget suite.  It is only registered
# when NOTDEC_SOLC is set, so the default test run stays independent of solc.
function(add_evm_solidity_pattern_compile_suite test_name cases_relpath
                                                budget_relpath)
	if(NOT NOTDEC_SOLC)
		return()
	endif()
	add_test(
		NAME ${test_name}
		COMMAND
			${Python3_EXECUTABLE}
			${CMAKE_CURRENT_SOURCE_DIR}/run_evm_solidity_pattern_compile_suite.py
			--binary
			$<TARGET_FILE:notdec>
			--cases
			${CMAKE_CURRENT_SOURCE_DIR}/${cases_relpath}
			--budget
			${CMAKE_CURRENT_SOURCE_DIR}/${budget_relpath}
			--project-root
			${PROJECT_SOURCE_DIR}
			--workdir
			${CMAKE_CURRENT_BINARY_DIR}/artifacts/${test_name}
			--solc
			"${NOTDEC_SOLC}"
	)
	# solc --via-ir on the largest corpus case dominates this suite's runtime
	# (about 24 min on the reference machine), leaving no headroom under
	# ctest's 1500 s default timeout.
	set_tests_properties(${test_name} PROPERTIES TIMEOUT 3600)
endfunction()

add_lifting_suite(
	notdec.lifting.wasm
	lifting/wasm/manifest.json
)

add_evm_solidity_patterns_suite(
	notdec.evm.solidity_patterns
	evm/solidity-patterns/manifest.json
)

add_evm_solidity_pattern_compile_suite(
	notdec.evm.solidity_pattern_compile
	evm/solidity-patterns/cases
	evm/solidity-patterns/compile-budget.json
)


add_evm_solidity_rewrite_suite(
	notdec.evm.solidity_rewrite
	evm/solidity-rewrite/manifest.json
)

add_evm_solidity_source_suite(
	notdec.evm.solidity_source
	evm/solidity-source/manifest.json
)

add_subdirectory(wide-const-store-to-memset)

add_type_recovery_suite(
	notdec.type_recovery.llvm_ir.tr_level_2
	type-recovery/llvm-ir/manifest.json
)

add_type_recovery_suite(
	notdec.type_recovery.evm.tr_level_2
	type-recovery/evm/manifest.json
)

add_type_recovery_suite(
	notdec.type_recovery.sysy.tr_level_2
	type-recovery/sysy/manifest.json
)

add_type_recovery_suite(
	notdec.type_recovery.realworld.tr_level_2
	type-recovery/realworld/manifest.json
)

# NameBindings 字段路径命名（点分嵌套 / union 分支 / padding 重命名）小单测。
add_executable(
	NameBindingsTest
	NameBindingsTest.cpp
)
target_link_libraries(
	NameBindingsTest
	GTest::gtest_main
	notdec-core
)
include(GoogleTest)
gtest_discover_tests(NameBindingsTest TEST_PREFIX "notdec.naming.")
