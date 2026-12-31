// Local NTFS evidence for immutable Script Blueprint binary inputs.
// No journal creation, modification or elevation. Unavailable evidence always
// leaves the regular content check in charge.
#pragma once

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Windows/WindowsSupport.h"
#include <winioctl.h>
#include <cstring>
#include <cwchar>
#include <cstddef>
#include <string>

namespace uecling::sbp {
struct BinaryInput {
  llvm::ScopedFileHandle File;

  bool open(llvm::StringRef Path) {
    if (!Path.ends_with_insensitive(".pcm") && !Path.ends_with_insensitive(".lib"))
      return false;
    wchar_t Disabled[2] = {};
    if (GetEnvironmentVariableW(L"UECLING_NO_SBP_INPUT_USN", Disabled, 2) == 1 && Disabled[0] == L'1')
      return false;
    llvm::SmallVector<wchar_t, 512> Name;
    if (llvm::sys::windows::widenPath(Path, Name))
      return false;
    Name.push_back(0);
    // Deny writers and replacement while checking the file and mapping its
    // bytes. A sharing violation falls back to the normal verifier.
    File = CreateFileW(Name.data(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    return bool(File);
  }

  std::string stamp() const {
    BY_HANDLE_FILE_INFORMATION Info{};
    wchar_t Fs[32] = {}, Path[1024] = {};
    if (!GetFileInformationByHandle(File, &Info) ||
        !GetVolumeInformationByHandleW(File, nullptr, 0, nullptr, nullptr, nullptr, Fs, 32) ||
        std::wcscmp(Fs, L"NTFS") != 0)
      return {};
    const DWORD Length = GetFinalPathNameByHandleW(File, Path, 1024, VOLUME_NAME_GUID);
    constexpr wchar_t Prefix[] = L"\\\\?\\Volume{";
    constexpr size_t Start = sizeof(Prefix) / sizeof(wchar_t) - 1, End = Start + 36;
    if (Length >= 1024 || Length < End + 2 || std::wcsncmp(Path, Prefix, Start) ||
        Path[End] != L'}' || Path[End + 1] != L'\\')
      return {};
    Path[End + 1] = 0;
    llvm::ScopedFileHandle Volume(CreateFileW(Path, GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!Volume)
      return {};

    DWORD Bytes = 0;
    BYTE Buffer[4096];
    if (!DeviceIoControl(Volume, FSCTL_QUERY_USN_JOURNAL, nullptr, 0,
                         Buffer, sizeof(Buffer), &Bytes, nullptr) || Bytes < sizeof(USN_JOURNAL_DATA_V0))
      return {};
    USN_JOURNAL_DATA_V0 Journal;
    std::memcpy(&Journal, Buffer, sizeof(Journal));
    constexpr DWORD PrefixSize = offsetof(USN_RECORD_V2, FileName);
    if (!DeviceIoControl(File, FSCTL_READ_FILE_USN_DATA, nullptr, 0,
                         Buffer, sizeof(Buffer), &Bytes, nullptr) || Bytes < PrefixSize)
      return {};
    USN_RECORD_V2 Record{};
    std::memcpy(&Record, Buffer, PrefixSize);
    const uint64_t Id = uint64_t(Info.nFileIndexHigh) << 32 | Info.nFileIndexLow;
    if (Record.MajorVersion != 2 || Record.RecordLength < PrefixSize || Record.RecordLength > Bytes ||
        Record.FileReferenceNumber != Id || !Journal.UsnJournalID || Record.Usn <= 0 ||
        Record.Usn < Journal.LowestValidUsn || Record.Usn >= Journal.NextUsn)
      return {};
    // Unlike directory replay, this uses the current file's own USN. A new
    // journal, another volume or a replacement file never shares a stamp.
    const uint64_t Size = uint64_t(Info.nFileSizeHigh) << 32 | Info.nFileSizeLow;
    const auto &Time = Info.ftLastWriteTime;
    const uint64_t Modified = uint64_t(Time.dwHighDateTime) << 32 | Time.dwLowDateTime;
    std::string Guid;
    for (size_t I = Start; I < End; ++I)
      Guid += static_cast<char>(Path[I]);
    return Guid + ":" + std::to_string(Info.dwVolumeSerialNumber) +
           ":" + std::to_string(Journal.UsnJournalID) + ":" + std::to_string(Id) + ":" +
           std::to_string(Record.Usn) + ":" + std::to_string(Size) + ":" + std::to_string(Modified);
  }
};
} // namespace uecling::sbp
