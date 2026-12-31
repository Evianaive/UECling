// Worker-local, single-TU storage. The original Clang libraries and class
// definitions are unchanged. Only a child can set a new logical end.
#pragma once
namespace clang::SrcMgr { class ContentCache; }
namespace uecling::span {
inline constexpr unsigned Extra = 65536;
inline const char *Target = nullptr;
inline const char *End = nullptr;
inline const clang::SrcMgr::ContentCache *Reserved = nullptr;
inline const char *MainPath = nullptr;
inline const char *ObjectPath = nullptr;
inline unsigned MainSize = 0;
inline bool DebugFileSeen = false;
} // namespace uecling::span
