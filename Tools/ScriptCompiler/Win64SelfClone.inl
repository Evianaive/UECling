// The x64 private ABI was checked against this host's installed ntdll.dll
// in the earlier Win64 self-clone probe's host-abi.log.
struct NativeCloneInfo {
  ULONG Length;
  HANDLE Process;
  HANDLE Thread;
  HANDLE ProcessId;
  HANDLE ThreadId;
  alignas(void *) unsigned char ImageInformation[64];
};

static_assert(sizeof(NativeCloneInfo) == 0x68);
static_assert(offsetof(NativeCloneInfo, Process) == 0x8);
static_assert(offsetof(NativeCloneInfo, Thread) == 0x10);
static_assert(offsetof(NativeCloneInfo, ProcessId) == 0x18);
static_assert(offsetof(NativeCloneInfo, ImageInformation) == 0x28);

using CloneUserProcess = LONG(NTAPI *)(ULONG, PSECURITY_DESCRIPTOR,
                                     PSECURITY_DESCRIPTOR, HANDLE, NativeCloneInfo *);
using TerminateSelf = LONG(NTAPI *)(HANDLE, LONG);
constexpr ULONG CreateSuspended = 1;
constexpr LONG StatusProcessCloned = 0x129;
constexpr DWORD PerChildTimeoutMs = 10000;

class OwnedHandle {
  HANDLE Value = nullptr;

public:
  explicit OwnedHandle(HANDLE value) : Value(value) {}
  ~OwnedHandle() {
    if (Value)
      CloseHandle(Value);
  }
  OwnedHandle(const OwnedHandle &) = delete;
  OwnedHandle &operator=(const OwnedHandle &) = delete;
  HANDLE Get() const { return Value; }
};

enum Stage : LONG {
  NoChildMarker,
  ParsingContinuation,
  Complete
};

constexpr size_t ArtifactCapacity = 8 * 1024 * 1024;
constexpr size_t DependencyCapacity = 1024 * 1024;

struct SharedProgress {
  volatile LONG Stage;
  volatile LONG ChildPid;
  // Actual byte counts, including results staged outside the inline slots.
  volatile LONG64 ArtifactLength;
  volatile LONG64 DependencyLength;
  char Artifact[ArtifactCapacity];
  char Dependencies[DependencyCapacity];
};

class SharedProgressView {
  SharedProgress *Value;

public:
  explicit SharedProgressView(HANDLE mapping)
      : Value(mapping ? static_cast<SharedProgress *>(
              MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(SharedProgress))) : nullptr) {}
  ~SharedProgressView() {
    if (Value)
      UnmapViewOfFile(Value);
  }
  SharedProgressView(const SharedProgressView &) = delete;
  SharedProgressView &operator=(const SharedProgressView &) = delete;
  SharedProgress *Get() const { return Value; }
};

void SetStage(SharedProgress *progress, Stage stage) {
  if (progress)
    InterlockedExchange(&progress->Stage, stage);
}

void ResetProgress(SharedProgress &progress) {
  InterlockedExchange(&progress.ChildPid, 0);
  InterlockedExchange64(&progress.ArtifactLength, 0);
  InterlockedExchange64(&progress.DependencyLength, 0);
  SetStage(&progress, NoChildMarker);
}

[[noreturn]] void FinishChild(TerminateSelf terminate, DWORD code) {
  terminate(reinterpret_cast<HANDLE>(static_cast<LONG_PTR>(-1)), static_cast<LONG>(code));
  __fastfail(FAST_FAIL_FATAL_APP_EXIT);
}
