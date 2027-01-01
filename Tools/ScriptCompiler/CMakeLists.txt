cmake_minimum_required(VERSION 3.24)
project(UEClingScriptCompiler LANGUAGES C CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "UEClingScriptCompiler requires Win64.")
endif()

find_package(LLVM 22.1.1 EXACT REQUIRED CONFIG)
find_package(Clang REQUIRED CONFIG)

# Keep a separate executable for disposable file TUs. Notebook children retain
# incremental parser state, while file children always exit after a single OBJ.
add_executable(UEClingFileCompileCloneWorker FileCompileCloneWorker.cpp FileFrontend.cpp DependencyScan.cpp)
if(MSVC)
  # Clang's generated driver option table uses the conforming preprocessor.
  set_source_files_properties(DependencyScan.cpp FileFrontend.cpp PROPERTIES COMPILE_OPTIONS "/Zc:preprocessor;/bigobj")
endif()
target_compile_features(UEClingFileCompileCloneWorker PRIVATE cxx_std_17)
target_compile_definitions(UEClingFileCompileCloneWorker PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(UEClingFileCompileCloneWorker SYSTEM PRIVATE ${CLANG_INCLUDE_DIRS} ${LLVM_INCLUDE_DIRS})
target_link_libraries(UEClingFileCompileCloneWorker PRIVATE clangInterpreter clangSerialization clangCodeGen
  clangFrontend clangDriver LLVMOrcJIT LLVMObject LLVMX86CodeGen LLVMX86AsmParser)
target_link_options(UEClingFileCompileCloneWorker PRIVATE /INCREMENTAL:NO)

# Source builds can opt into the CodeGen hooks. Prebuilt SDKs without
# the exact matching sources continue to build a normal clone worker.
set(UECLING_CLANG_SOURCE "${LLVM_BUILD_MAIN_SRC_DIR}/../clang" CACHE PATH "Matching Clang 22.1.1 source directory")
set(companion_default OFF)
if(MSVC AND NOT BUILD_SHARED_LIBS AND NOT LLVM_LINK_LLVM_DYLIB AND NOT CLANG_LINK_CLANG_DYLIB
    AND EXISTS "${UECLING_CLANG_SOURCE}/lib/CodeGen/CGDebugInfo.cpp")
  set(companion_default ON)
endif()
option(UECLING_BUILD_PCM_COMPANIONS "Enable per-file PCM companion support in the Win64 worker" ${companion_default})
if(UECLING_BUILD_PCM_COMPANIONS)
  add_subdirectory(PcmCompanions)
endif()
option(UECLING_BUILD_SCRIPT_RELOAD "Capture native script layouts and generate optional reloadable functions" ${companion_default})
if(UECLING_BUILD_SCRIPT_RELOAD)
  add_subdirectory(ScriptReload)
endif()
option(UECLING_BUILD_FILE_PREFIX "Experimental, resumable main-file headers in the Win64 file worker" OFF)
if(UECLING_BUILD_FILE_PREFIX)
  add_subdirectory(FilePrefix)
  target_link_libraries(UEClingFileCompileCloneWorker PRIVATE LLVMTransformUtils)
endif()

if(MSVC)
  target_compile_options(UEClingFileCompileCloneWorker PRIVATE /utf-8 /MP1)
endif()

# Both ends of the file-method protocol can be built against a single Clang
# checkout, including on a machine without a separate LLD or CppInterOp SDK.
option(UECLING_FILE_WORKERS_ONLY "Build just the paired Win64 file workers" OFF)
if(UECLING_BUILD_FILE_PREFIX OR UECLING_FILE_WORKERS_ONLY)
  add_subdirectory(MethodIncremental)
  set_target_properties(UEClingMethodCompiler PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
  add_custom_target(UEClingFileMethods ALL DEPENDS UEClingFileCompileCloneWorker UEClingMethodCompiler)
endif()
if(UECLING_FILE_WORKERS_ONLY)
  return()
endif()

find_package(LLD REQUIRED CONFIG)

set(CPPINTEROP_ARTIFACT_ROOT "" CACHE PATH "Matching Win64 RelWithDebInfo CppInterOp artifact root")
set(cppinterop_include "${CPPINTEROP_ARTIFACT_ROOT}/include")
set(cppinterop_lib "${CPPINTEROP_ARTIFACT_ROOT}/lib/RelWithDebInfo/clangCppInterOp.lib")
set(cppinterop_dll "${CPPINTEROP_ARTIFACT_ROOT}/bin/RelWithDebInfo/clangCppInterOp.dll")
foreach(required_file IN ITEMS
    "${cppinterop_include}/CppInterOp/CppInterOp.h"
    "${cppinterop_lib}"
    "${cppinterop_dll}")
  if(NOT EXISTS "${required_file}")
    message(FATAL_ERROR "Missing matching CppInterOp artifact: ${required_file}")
  endif()
endforeach()

add_executable(UEClingScriptCompiler Main.cpp NotebookArtifactCompiler.cpp NotebookInterpreter.cpp NotebookWarmCompiler.cpp TypedAst.cpp)
target_compile_features(UEClingScriptCompiler PRIVATE cxx_std_17)
target_compile_definitions(UEClingScriptCompiler PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(UEClingScriptCompiler PRIVATE ../../Source/ClingRuntime/Private)
target_include_directories(UEClingScriptCompiler SYSTEM PRIVATE
  "${cppinterop_include}" ${LLVM_INCLUDE_DIRS} ${LLD_INCLUDE_DIRS} ${CLANG_INCLUDE_DIRS})
target_link_libraries(UEClingScriptCompiler PRIVATE
  "${cppinterop_lib}" lldCOFF lldCommon clangInterpreter clangSerialization
  clangCodeGen clangFrontend LLVMLinker LLVMOrcJIT LLVMObject LLVMX86CodeGen LLVMX86AsmParser LLVMSupport)

add_custom_command(TARGET UEClingScriptCompiler POST_BUILD
  COMMAND "${CMAKE_COMMAND}" -E copy_if_different
    "${cppinterop_dll}" "$<TARGET_FILE_DIR:UEClingScriptCompiler>"
  VERBATIM)

# Optional Notebook experiment, deliberately separate from ClingRuntime.
add_library(UEClingMemoryLink SHARED NotebookMemoryLink.cpp Win64Allocation.cpp)
target_compile_features(UEClingMemoryLink PRIVATE cxx_std_17)
target_compile_definitions(UEClingMemoryLink PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(UEClingMemoryLink SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
target_link_libraries(UEClingMemoryLink PRIVATE LLVMOrcJIT LLVMX86CodeGen LLVMX86AsmParser)
target_link_options(UEClingMemoryLink PRIVATE /INCREMENTAL:NO /OPT:REF)
if(MSVC)
  foreach(worker IN ITEMS UEClingScriptCompiler UEClingMemoryLink)
    target_compile_options(${worker} PRIVATE /utf-8 /MP1)
  endforeach()
endif()
