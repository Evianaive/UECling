// Win64 MSVC ABI. These are the UE global replacements emitted by UBT's
// PerModuleInline.gen.cpp. The DLL exporter and both linkers use this same list.
// Include with UECLING_WIN64_OPERATOR defined. Deliberately no include guard.

// operator new
UECLING_WIN64_OPERATOR("??2@YAPEAX_K@Z")
UECLING_WIN64_OPERATOR("??2@YAPEAX_KAEBUnothrow_t@std@@@Z")
UECLING_WIN64_OPERATOR("??2@YAPEAX_KW4align_val_t@std@@@Z")
UECLING_WIN64_OPERATOR("??2@YAPEAX_KW4align_val_t@std@@AEBUnothrow_t@1@@Z")

// operator new[]
UECLING_WIN64_OPERATOR("??_U@YAPEAX_K@Z")
UECLING_WIN64_OPERATOR("??_U@YAPEAX_KAEBUnothrow_t@std@@@Z")
UECLING_WIN64_OPERATOR("??_U@YAPEAX_KW4align_val_t@std@@@Z")
UECLING_WIN64_OPERATOR("??_U@YAPEAX_KW4align_val_t@std@@AEBUnothrow_t@1@@Z")

// operator delete
UECLING_WIN64_OPERATOR("??3@YAXPEAX@Z")
UECLING_WIN64_OPERATOR("??3@YAXPEAXAEBUnothrow_t@std@@@Z")
UECLING_WIN64_OPERATOR("??3@YAXPEAXW4align_val_t@std@@@Z")
UECLING_WIN64_OPERATOR("??3@YAXPEAXW4align_val_t@std@@AEBUnothrow_t@1@@Z")
UECLING_WIN64_OPERATOR("??3@YAXPEAX_K@Z")
UECLING_WIN64_OPERATOR("??3@YAXPEAX_KAEBUnothrow_t@std@@@Z")
UECLING_WIN64_OPERATOR("??3@YAXPEAX_KW4align_val_t@std@@@Z")
UECLING_WIN64_OPERATOR("??3@YAXPEAX_KW4align_val_t@std@@AEBUnothrow_t@1@@Z")

// operator delete[]
UECLING_WIN64_OPERATOR("??_V@YAXPEAX@Z")
UECLING_WIN64_OPERATOR("??_V@YAXPEAXAEBUnothrow_t@std@@@Z")
UECLING_WIN64_OPERATOR("??_V@YAXPEAXW4align_val_t@std@@@Z")
UECLING_WIN64_OPERATOR("??_V@YAXPEAXW4align_val_t@std@@AEBUnothrow_t@1@@Z")
UECLING_WIN64_OPERATOR("??_V@YAXPEAX_K@Z")
UECLING_WIN64_OPERATOR("??_V@YAXPEAX_KAEBUnothrow_t@std@@@Z")
UECLING_WIN64_OPERATOR("??_V@YAXPEAX_KW4align_val_t@std@@@Z")
UECLING_WIN64_OPERATOR("??_V@YAXPEAX_KW4align_val_t@std@@AEBUnothrow_t@1@@Z")
