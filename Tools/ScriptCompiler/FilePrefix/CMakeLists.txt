# Operate only on build-local copies of the matching Clang sources. No
# private field offsets, replacement headers or changes to the SDK archives.
set(worker UEClingFileCompileCloneWorker)
if(NOT MSVC OR LLVM_LINK_LLVM_DYLIB OR CLANG_LINK_CLANG_DYLIB OR BUILD_SHARED_LIBS)
  message(FATAL_ERROR "File prefixes require the static Win64 Clang 22 build")
endif()

function(load_span_source unit)
  set(input "${UECLING_CLANG_SOURCE}/lib/${unit}.cpp")
  if(ARGC GREATER 1)
    set(input "${ARGV1}/lib/${unit}.cpp")
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${input}")
  file(READ "${input}" text)
  string(REPLACE "\r\n" "\n" text "${text}")
  set(unit_path "${input}" PARENT_SCOPE)
  set(code "// Modified by UECling for its private file Worker. See FilePrefix/CMakeLists.txt.\n#include \"PrefixSpan.h\"\n${text}" PARENT_SCOPE)
endfunction()

function(span_hook anchor replacement)
  string(FIND "${code}" "${anchor}" first)
  string(FIND "${code}" "${anchor}" last REVERSE)
  if(first LESS 0 OR NOT first EQUAL last)
    message(FATAL_ERROR "Incompatible Clang source in ${unit_path} at ${anchor}")
  endif()
  string(REPLACE "${anchor}" "${replacement}" changed "${code}")
  set(code "${changed}" PARENT_SCOPE)
endfunction()

function(add_span_source)
  get_filename_component(name "${unit_path}" NAME)
  get_filename_component(folder "${unit_path}" DIRECTORY)
  set(output "${CMAKE_CURRENT_BINARY_DIR}/${name}")
  file(WRITE "${output}.in" "${code}")
  configure_file("${output}.in" "${output}" COPYONLY)
  target_sources(${worker} PRIVATE "${output}")
  set_source_files_properties("${output}" TARGET_DIRECTORY ${worker} PROPERTIES
    INCLUDE_DIRECTORIES "${folder}"
    COMPILE_OPTIONS "/Zc:__cplusplus;/bigobj;/Gw;/EHs-c-;/GR-"
    COMPILE_DEFINITIONS "_HAS_EXCEPTIONS=0;CLANG_BUILD_STATIC;_CRT_SECURE_NO_WARNINGS;_SCL_SECURE_NO_WARNINGS;UNICODE;_UNICODE;__STDC_CONSTANT_MACROS;__STDC_FORMAT_MACROS;__STDC_LIMIT_MACROS")
endfunction()

# Reserve source location IDs, never trailing characters in the file. The
# main file and its line cache must describe exactly the bytes of this edit.
load_span_source(Basic/SourceManager)
set(site "  unsigned FileSize = File.getSize();")
span_hook("${site}" "${site}
  if (uecling::span::Target && !uecling::span::Reserved) {
    auto Data = File.getBufferDataIfLoaded();
    if (Data && Data->data() == uecling::span::Target && Data->size() == FileSize) {
      FileSize += uecling::span::Extra;
      uecling::span::Reserved = &File;
    }
  }")
set(site "  int ID = FID.ID;\n  SourceLocation::UIntTy NextOffset;")
span_hook("${site}" "  if (uecling::span::Reserved && Entry.isFile() &&
      &Entry.getFile().getContentCache() == uecling::span::Reserved)
    return uecling::span::Reserved->getSize();
${site}")
set(site "  IR.setBuffer(std::move(Buffer));")
span_hook("${site}" "  if (&IR == uecling::span::Reserved) {
    IR.SourceLineCache = {};
    LastLineNoFileIDQuery = FileID();
  }
${site}")
add_span_source()

# The child resumes at the end of a plain identifier. Teach seek about
# the new logical size for this one call, retaining all other lexer state.
load_span_source(Lex/Lexer)
set(site "void Lexer::seek(unsigned Offset, bool IsAtStartOfLine) {")
span_hook("${site}" "${site}
  if (uecling::span::End && BufferStart == uecling::span::Target)
    BufferEnd = uecling::span::End;")
add_span_source()
target_include_directories(${worker} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(${worker} PRIVATE UECLING_FILE_PREFIX=1)

# A DIFile for the main file can be created before the first declaration.
# Bind its CodeView checksum and OBJ name only when the child emits them.
set(UECLING_LLVM_SOURCE "${UECLING_CLANG_SOURCE}/../llvm" CACHE PATH "Matching LLVM 22.1.1 source directory")
load_span_source(CodeGen/AsmPrinter/CodeViewDebug "${UECLING_LLVM_SOURCE}")
set(site "#include \"CodeViewDebug.h\"")
span_hook("${site}" "${site}
#include \"llvm/Support/MD5.h\"
#include \"llvm/Support/SHA1.h\"
#include \"llvm/Support/SHA256.h\"")
set(site "      std::string Checksum = fromHex(F->getChecksum()->Value);")
span_hook("${site}" "${site}
      if (uecling::span::MainPath && FullPath.equals_insensitive(uecling::span::MainPath)) {
        auto Data = arrayRefFromStringRef(StringRef(uecling::span::Target, uecling::span::MainSize));
        auto SetDigest = [&](const auto &Hash) {
          Checksum.assign(reinterpret_cast<const char *>(Hash.data()), Hash.size());
          uecling::span::DebugFileSeen = true;
        };
        switch (F->getChecksum()->Kind) {
        case DIFile::CSK_MD5: SetDigest(MD5::hash(Data)); break;
        case DIFile::CSK_SHA1: SetDigest(SHA1::hash(Data)); break;
        case DIFile::CSK_SHA256: SetDigest(SHA256::hash(Data)); break;
        }
      }")
set(site "  StringRef PathRef(CompilerInfoAsm->TM.Options.ObjectFilenameForDebug);")
span_hook("${site}" "${site}
  if (uecling::span::ObjectPath && !PathRef.empty())
    PathRef = uecling::span::ObjectPath;")
add_span_source()
