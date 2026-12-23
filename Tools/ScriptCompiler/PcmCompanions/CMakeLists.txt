# Only the clone executable links these two translation units. Never patch
# the checkout or the clangCodeGen archive used by other tools.
set(codegen "${UECLING_CLANG_SOURCE}/lib/CodeGen")
set(generated "${LLVM_BINARY_DIR}/tools/clang/lib/CodeGen")
set(worker UEClingFileCompileCloneWorker)
if(NOT MSVC OR LLVM_LINK_LLVM_DYLIB OR CLANG_LINK_CLANG_DYLIB OR BUILD_SHARED_LIBS)
  message(FATAL_ERROR "PCM companions require the static Win64 Clang 22 build")
endif()

function(load_unit unit)
  set(input "${codegen}/${unit}.cpp")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${input}")
  file(READ "${input}" text)
  string(REPLACE "\r\n" "\n" text "${text}")
  set(source "#include \"PcmCompanions.h\"\n${text}" PARENT_SCOPE)
endfunction()

function(insert_hook anchor replacement)
  string(FIND "${source}" "${anchor}" first)
  string(FIND "${source}" "${anchor}" last REVERSE)
  if(first LESS 0 OR NOT first EQUAL last)
    message(FATAL_ERROR "Incompatible Clang CodeGen source. Expected one occurrence of ${anchor}")
  endif()
  string(REPLACE "${anchor}" "${replacement}" changed "${source}")
  set(source "${changed}" PARENT_SCOPE)
endfunction()

function(add_unit unit)
  set(output "${CMAKE_CURRENT_BINARY_DIR}/${unit}.cpp")
  file(WRITE "${output}.in" "${source}")
  configure_file("${output}.in" "${output}" COPYONLY)
  target_sources(${worker} PRIVATE "${output}")
  set_source_files_properties("${output}" TARGET_DIRECTORY ${worker} PROPERTIES
    COMPILE_OPTIONS "/Zc:__cplusplus;/bigobj;/Gw;/EHs-c-;/GR-"
    COMPILE_DEFINITIONS "_HAS_EXCEPTIONS=0;CLANG_BUILD_STATIC;_CRT_SECURE_NO_WARNINGS;_SCL_SECURE_NO_WARNINGS;UNICODE;_UNICODE;__STDC_CONSTANT_MACROS;__STDC_FORMAT_MACROS;__STDC_LIMIT_MACROS")
endfunction()

load_unit(CGDebugInfo)
set(hook "static bool isDefinedInClangModule(const RecordDecl *RD) {")
insert_hook("${hook}" "${hook}
  if (uecling::pcm::takeType(RD)) return true;
  if (uecling::pcm::provideType(RD)) return false;")
set(hook "  if (DebugTypeExtRefs && isDefinedInClangModule(RD->getDefinition()))\n    return true;")
insert_hook("${hook}" "  if (DebugTypeExtRefs && uecling::pcm::provideType(RD->getDefinition())) return false;\n${hook}")
set(hook "CGDebugInfo::CreateTypeDefinition(const RecordType *Ty) {\n  RecordDecl *RD = Ty->getDecl()->getDefinitionOrSelf();")
insert_hook("${hook}" "${hook}\n  uecling::pcm::observeDefinition(RD);")
add_unit(CGDebugInfo)

load_unit(CodeGenModule)
set(hook "    EmitGlobalDefinition(D, GV);")
insert_hook("${hook}" "    if (!getCodeGenOpts().OptimizationLevel && uecling::pcm::takeMethod(D.getDecl(), GV)) continue;\n${hook}")
add_unit(CodeGenModule)

target_include_directories(${worker} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${codegen}" "${generated}")
target_sources(${worker} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/PcmCompanions.cpp")
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/PcmCompanions.cpp" TARGET_DIRECTORY ${worker}
  PROPERTIES COMPILE_OPTIONS "/Zc:preprocessor;/bigobj")
target_compile_definitions(${worker} PRIVATE UECLING_PCM_COMPANIONS=1)
