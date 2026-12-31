# Use a build-local copy. The installed SDK, notebook and LLVM checkout are
# untouched. The hook runs after the last deferred definition and before
# Clang releases the AST. No second parser or changed compiler arguments.
set(worker UEClingFileCompileCloneWorker)
if(NOT MSVC OR LLVM_LINK_LLVM_DYLIB OR CLANG_LINK_CLANG_DYLIB OR BUILD_SHARED_LIBS)
  message(FATAL_ERROR "Script reload requires the static Win64 Clang 22 build")
endif()
set(codegen "${UECLING_CLANG_SOURCE}/lib/CodeGen")
set(input "${codegen}/CodeGenAction.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${input}")
file(READ "${input}" source)
string(REPLACE "\r\n" "\n" source "${source}")
set(anchor "  LLVMContext &Ctx = getModule()->getContext();")
string(FIND "${source}" "${anchor}" first)
string(FIND "${source}" "${anchor}" last REVERSE)
if(first LESS 0 OR NOT first EQUAL last)
  message(FATAL_ERROR "Unsupported Clang CodeGenAction.cpp")
endif()
string(REPLACE "${anchor}" "  if (!Diags.hasErrorOccurred()) uecling::reload::process(C, *Gen, *getModule(), CodeGenOpts.OptimizationLevel != 0);\n${anchor}" source "${source}")
set(output "${CMAKE_CURRENT_BINARY_DIR}/CodeGenAction.cpp")
file(WRITE "${output}.in" "// Modified by UECling for its private file Worker. See ScriptReload/CMakeLists.txt.\n#include \"ScriptReload.h\"\n${source}")
configure_file("${output}.in" "${output}" COPYONLY)
target_sources(${worker} PRIVATE "${output}" ScriptReload.cpp FunctionReload.cpp)
target_compile_definitions(${worker} PRIVATE UECLING_SCRIPT_RELOAD=1)
target_include_directories(${worker} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${codegen}" "${LLVM_BINARY_DIR}/tools/clang/lib/CodeGen")
set_source_files_properties("${output}" TARGET_DIRECTORY ${worker} PROPERTIES
  COMPILE_OPTIONS "/Zc:__cplusplus;/bigobj;/Gw;/EHs-c-;/GR-"
  COMPILE_DEFINITIONS "_HAS_EXCEPTIONS=0;CLANG_BUILD_STATIC;_CRT_SECURE_NO_WARNINGS;_SCL_SECURE_NO_WARNINGS;UNICODE;_UNICODE;__STDC_CONSTANT_MACROS;__STDC_FORMAT_MACROS;__STDC_LIMIT_MACROS")
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/ScriptReload.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/FunctionReload.cpp"
  TARGET_DIRECTORY ${worker} PROPERTIES COMPILE_OPTIONS "/Zc:preprocessor;/bigobj")
