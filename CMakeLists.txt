cmake_minimum_required(VERSION 3.13.4)
project(notdec
	LANGUAGES C CXX
	VERSION 0.0.1
)

include(CTest)

# Enable assertions in RelWithDebInfo build
string( REPLACE "-DNDEBUG" "" CMAKE_CXX_FLAGS_RELWITHDEBINFO "${CMAKE_CXX_FLAGS_RELWITHDEBINFO}")

# https://github.com/banach-space/llvm-tutor/blob/main/CMakeLists.txt
#===============================================================================
# 1. VERIFY LLVM INSTALLATION DIR
# This is just a bit of a sanity checking.
#===============================================================================
set(NOTDEC_LLVM_MAJOR_VERSION "22" CACHE STRING "Expected LLVM major version")
set(LT_LLVM_INSTALL_DIR "${CMAKE_CURRENT_LIST_DIR}/llvm-22.1.0.obj" CACHE PATH "LLVM installation directory")

# 1.1 Check the "include| directory
set(LT_LLVM_INCLUDE_DIR "${LT_LLVM_INSTALL_DIR}/include/llvm")
if(NOT EXISTS "${LT_LLVM_INCLUDE_DIR}")
message(FATAL_ERROR
	" LT_LLVM_INSTALL_DIR (${LT_LLVM_INCLUDE_DIR}) is invalid.")
endif()

# 1.2 Check that the LLVMConfig.cmake file exists (the location depends on the
# OS)
set(LT_VALID_INSTALLATION FALSE)
set(NOTDEC_LLVM_CMAKE_DIR "")

# Ubuntu + Darwin
if(EXISTS "${LT_LLVM_INSTALL_DIR}/lib/cmake/llvm/LLVMConfig.cmake")
	set(LT_VALID_INSTALLATION TRUE)
	set(NOTDEC_LLVM_CMAKE_DIR "${LT_LLVM_INSTALL_DIR}/lib/cmake/llvm")
endif()

# Fedora
if(EXISTS "${LT_LLVM_INSTALL_DIR}/lib64/cmake/llvm/LLVMConfig.cmake")
	set(LT_VALID_INSTALLATION TRUE)
	set(NOTDEC_LLVM_CMAKE_DIR "${LT_LLVM_INSTALL_DIR}/lib64/cmake/llvm")
endif()

if(NOT ${LT_VALID_INSTALLATION})
	message(FATAL_ERROR
		"LLVM installation directory, (${LT_LLVM_INSTALL_DIR}), is invalid. Couldn't
		find LLVMConfig.cmake.")
endif()

set(NOTDEC_LLVM_INSTALL_DIR "${LT_LLVM_INSTALL_DIR}" CACHE PATH "LLVM installation directory for NotDec subprojects" FORCE)

#===============================================================================
# 2. LOAD LLVM CONFIGURATION
#    For more: http://llvm.org/docs/CMake.html#embedding-llvm-in-your-project
#===============================================================================
# Add the location of LLVMConfig.cmake to CMake search paths (so that
# find_package can locate it)
# Note: On Fedora, when using the pre-compiled binaries installed with `dnf`,
# LLVMConfig.cmake is located in "/usr/lib64/cmake/llvm". But this path is
# among other paths that will be checked by default when using
# `find_package(llvm)`. So there's no need to add it here.
set(LLVM_DIR "${NOTDEC_LLVM_CMAKE_DIR}" CACHE PATH "LLVM CMake package directory" FORCE)
list(PREPEND CMAKE_PREFIX_PATH "${NOTDEC_LLVM_CMAKE_DIR}")

find_package(LLVM REQUIRED CONFIG)

# See: https://stackoverflow.com/questions/55921707/setting-path-to-clang-library-in-cmake
set(Clang_DIR "${LT_LLVM_INSTALL_DIR}/lib/cmake/clang" CACHE PATH "Clang CMake package directory" FORCE)
list(PREPEND CMAKE_PREFIX_PATH "${LT_LLVM_INSTALL_DIR}/lib/cmake/clang/")
find_package(Clang REQUIRED CONFIG)

# Another sanity check
if(NOT "${NOTDEC_LLVM_MAJOR_VERSION}" VERSION_EQUAL "${LLVM_VERSION_MAJOR}")
	message(FATAL_ERROR "Found LLVM ${LLVM_VERSION_MAJOR}, but need LLVM ${NOTDEC_LLVM_MAJOR_VERSION}")
endif()

message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION}")
message(STATUS "Using LLVMConfig.cmake in: ${LT_LLVM_INSTALL_DIR}")

message("LLVM STATUS:
	Definitions ${LLVM_DEFINITIONS}
	Includes    ${LLVM_INCLUDE_DIRS}
	Libraries   ${LLVM_LIBRARY_DIRS}
	Targets     ${LLVM_TARGETS_TO_BUILD}"
)

option(NOTDEC_PREFER_SHARED_LLVM "Prefer linking against shared LLVM/Clang libraries when available." ON)

unset(NOTDEC_LLVM_DYLIB CACHE)
find_library(NOTDEC_LLVM_DYLIB
	NAMES LLVM LLVM-${NOTDEC_LLVM_MAJOR_VERSION}
	HINTS ${LLVM_LIBRARY_DIRS} "${LT_LLVM_INSTALL_DIR}/lib" "${LT_LLVM_INSTALL_DIR}/lib64"
	NO_DEFAULT_PATH
)
unset(NOTDEC_CLANG_CPP_LIBRARY CACHE)
find_library(NOTDEC_CLANG_CPP_LIBRARY
	NAMES clang-cpp
	HINTS ${CLANG_LIBRARY_DIRS} "${LT_LLVM_INSTALL_DIR}/lib" "${LT_LLVM_INSTALL_DIR}/lib64"
	NO_DEFAULT_PATH
)

set(NOTDEC_HAVE_SHARED_LLVM OFF)
if (NOTDEC_PREFER_SHARED_LLVM AND NOTDEC_LLVM_DYLIB)
	set(NOTDEC_HAVE_SHARED_LLVM ON)
endif ()

set(NOTDEC_HAVE_SHARED_CLANG OFF)
if (NOTDEC_PREFER_SHARED_LLVM AND NOTDEC_CLANG_CPP_LIBRARY)
	set(NOTDEC_HAVE_SHARED_CLANG ON)
endif ()

add_library(notdec_llvm_deps INTERFACE)
if (NOTDEC_HAVE_SHARED_LLVM)
	target_link_libraries(notdec_llvm_deps INTERFACE ${NOTDEC_LLVM_DYLIB})
	message(STATUS "NotDec will prefer shared LLVM: ${NOTDEC_LLVM_DYLIB}")
else ()
	message(STATUS "NotDec will use LLVM component libraries")
endif ()

add_library(notdec_clang_deps INTERFACE)
if (NOTDEC_HAVE_SHARED_CLANG)
	target_link_libraries(notdec_clang_deps INTERFACE ${NOTDEC_CLANG_CPP_LIBRARY})
	message(STATUS "NotDec will prefer shared Clang: ${NOTDEC_CLANG_CPP_LIBRARY}")
else ()
	message(STATUS "NotDec will use Clang component libraries")
endif ()

# Set the LLVM header and library paths
include_directories(SYSTEM ${LLVM_INCLUDE_DIRS})
link_directories(${LLVM_LIBRARY_DIRS})
add_definitions(${LLVM_DEFINITIONS})

# Clang header and library paths
include_directories(SYSTEM ${CLANG_INCLUDE_DIRS})
link_directories(${CLANG_LIBRARY_DIRS})
add_definitions(${CLANG_DEFINITIONS})

#===============================================================================
# 3. LLVM-TUTOR BUILD CONFIGURATION
#===============================================================================
# Use the same C++ standard as LLVM does
set(CMAKE_CXX_STANDARD 17 CACHE STRING "")

# Build type
if (NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Debug CACHE
			STRING "Build type (default Debug):" FORCE)
endif()

# Compiler flags
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall\
	-fdiagnostics-color=always")

# LLVM is normally built without RTTI. Be consistent with that.
if(NOT LLVM_ENABLE_RTTI)
	set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-rtti")
endif()

# -fvisibility-inlines-hidden is set when building LLVM and on Darwin warnings
# are triggered if llvm-tutor is built without this flag (though otherwise it
# builds fine). For consistency, add it here too.
include(CheckCXXCompilerFlag)
check_cxx_compiler_flag("-fvisibility-inlines-hidden" SUPPORTS_FVISIBILITY_INLINES_HIDDEN_FLAG)
if (${SUPPORTS_FVISIBILITY_INLINES_HIDDEN_FLAG} EQUAL "1")
	set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fvisibility-inlines-hidden")
endif()

# Set the build directories
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/lib")

#===============================================================================
# 其他依赖配置
#===============================================================================

include(FetchContent)
if(NOT TARGET gtest AND NOT TARGET GTest::gtest)
	FetchContent_Declare(
	  googletest
	  URL https://github.com/google/googletest/archive/03597a01ee50ed33e9dfd640b249b4be3799d395.zip
	  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
	)
	# For Windows: Prevent overriding the parent project's compiler/linker settings
	set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
	FetchContent_MakeAvailable(googletest)
endif()

if(TARGET gtest AND NOT TARGET GTest::gtest)
	add_library(GTest::gtest ALIAS gtest)
endif()

if(TARGET gtest_main AND NOT TARGET GTest::gtest_main)
	add_library(GTest::gtest_main ALIAS gtest_main)
endif()

#===============================================================================
# 以下为项目自己的CMake相关配置
#===============================================================================

option(NOTDEC_ENABLE_WASM "Enable wasm decompilation support." ON)
option(NOTDEC_ENABLE_LLVM2C "Enable notdec llvm2c backend." ON)
option(NOTDEC_ENABLE_BINARYSUB_PARALLEL
	"Enable oneTBB based parallel binarysub bulk simplifier." ON)
# Field provenance is on by default: the type-recovery diagnostics log origin
# ids, and the saved experiment builds all used this setting. Passing
# -DNOTDEC_ENABLE_BINARYSUB_FIELD_ORIGINS=OFF restores the lean layout.
option(NOTDEC_ENABLE_BINARYSUB_FIELD_ORIGINS
	"Enable binarysub per-field origin carriage (field-level provenance)." ON)
# TODO add tests

set(BINARYSUB_ENABLE_TBB_PARALLEL ${NOTDEC_ENABLE_BINARYSUB_PARALLEL}
	CACHE BOOL "Enable oneTBB based parallel bulk simplifier" FORCE)
set(BINARYSUB_ENABLE_FIELD_ORIGINS ${NOTDEC_ENABLE_BINARYSUB_FIELD_ORIGINS}
	CACHE BOOL "Enable per-field origin carriage" FORCE)
# Field provenance is stamped through the bound-origin channel, so compile the
# latter in whenever the former is on; BOUND can still be enabled on its own.
if(NOTDEC_ENABLE_BINARYSUB_FIELD_ORIGINS)
	set(BINARYSUB_ENABLE_BOUND_ORIGINS ON
		CACHE BOOL "Enable per-bound origin tracking" FORCE)
endif()
add_subdirectory(external/binarysub)

# The submodule SysY suites compile their corpus with clang; this repo ships one
# under the local LLVM install, and some machines have no system clang at all.
# Submodules receive it as NOTDEC_TEST_CLANG and pass it to make.
set(NOTDEC_TEST_CLANG "" CACHE FILEPATH
	"clang used by the submodule test suites (default: the bundled LLVM clang)")
if (NOT NOTDEC_TEST_CLANG AND EXISTS "${LT_LLVM_INSTALL_DIR}/bin/clang")
	set(NOTDEC_TEST_CLANG "${LT_LLVM_INSTALL_DIR}/bin/clang" CACHE FILEPATH
		"clang used by the submodule test suites (default: the bundled LLVM clang)"
		FORCE)
endif ()

if (NOTDEC_ENABLE_WASM)
	add_subdirectory(external/NotDec-wasm2llvm)
	
	# 定义相关宏，方便条件编译
	add_compile_definitions(NOTDEC_ENABLE_WASM)
endif ()

if (NOTDEC_ENABLE_LLVM2C)
	add_subdirectory(external/NotDec-llvm2c)
	add_compile_definitions(NOTDEC_ENABLE_LLVM2C)
endif ()

include_directories(${PROJECT_SOURCE_DIR}/include/notdec)
include_directories(${PROJECT_SOURCE_DIR}/include)
include_directories(${CMAKE_BINARY_DIR})

add_subdirectory(src)

if (BUILD_TESTING)
	add_subdirectory(unittests)
	add_subdirectory(test)
endif ()


#===============================================================================
# Type-recovery Pass library packaging
#===============================================================================
install(TARGETS
notdec-typerecovery
notdec-evm-pattern-utils
notdec-backend-core
binarysub_lib
ARCHIVE DESTINATION lib COMPONENT notdec-typerecovery
LIBRARY DESTINATION lib COMPONENT notdec-typerecovery
)

# MLsubInternal.h is shared by the type-recovery translation units only; it is
# not part of the installed pass-library interface.
install(DIRECTORY include/ DESTINATION include
COMPONENT notdec-typerecovery
PATTERN "MLsubInternal.h" EXCLUDE)
install(DIRECTORY external/binarysub/include/ DESTINATION include
COMPONENT notdec-typerecovery)
install(DIRECTORY external/NotDec-llvm2c/include/ DESTINATION include
COMPONENT notdec-typerecovery)

configure_file(
"${PROJECT_SOURCE_DIR}/cmake/notdec-typerecovery.pc.in"
"${PROJECT_BINARY_DIR}/notdec-typerecovery.pc"
@ONLY
)
install(FILES "${PROJECT_BINARY_DIR}/notdec-typerecovery.pc"
DESTINATION lib/pkgconfig
COMPONENT notdec-typerecovery
)
