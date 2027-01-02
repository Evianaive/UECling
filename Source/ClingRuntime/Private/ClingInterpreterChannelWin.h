#pragma once

// Both the Win64 compiler executable and ClingRuntime use this wire layout.
#include <cstdint>
#include <cstring>
#include <intrin.h>
#include <string>

namespace UEClingIPC
{
constexpr DWORD MaxMessageBytes = 16 * 1024 * 1024;
constexpr DWORD DataOffset = 64 * 1024;
constexpr DWORD MappingBytes = DataOffset + 2 * MaxMessageBytes;
constexpr LONG ProtocolVersion = 1;
// Optional compiler features are negotiated separately from the channel.
// Older Workers can still handle an ordinary script or Notebook request.
constexpr int32_t ScriptEditRevision = 1;

struct FHandle
{
	FHandle() = default;
	explicit FHandle(HANDLE Handle) : Value(Handle) {}
	~FHandle() { Reset(); }
	FHandle(const FHandle&) = delete;
	FHandle& operator=(const FHandle&) = delete;
	HANDLE Get() const { return Value; }
	HANDLE Release() { const HANDLE Handle = Value; Value = nullptr; return Handle; }
	explicit operator bool() const { return Value && Value != INVALID_HANDLE_VALUE; }
	void Reset(HANDLE Handle = nullptr)
	{
		if (*this)
		{
			::CloseHandle(Value);
		}
		Value = Handle;
	}

private:
	HANDLE Value = nullptr;
};

struct FMessage
{
	volatile LONG Size;
	volatile LONG Sequence;
};

struct FControl
{
	volatile LONG Version;
	FMessage Request;
	FMessage Reply;
	void* volatile ClonedRequest;
	void* volatile ClonedReply;
	void* volatile ClonedStop;
};

// The controller holds a single request in flight. Each side copies a reply to
// private storage before parsing it. A corrupt length can never expand a view.
class FChannel
{
public:
	FChannel() = default;
	~FChannel() { Reset(); }
	FChannel(const FChannel&) = delete;
	FChannel& operator=(const FChannel&) = delete;

	bool Create(const wchar_t* Name)
	{
		Reset();
		const std::wstring Base(Name);
		Mapping.Reset(::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
			0, MappingBytes, (Base + L".data").c_str()));
		if (!Mapping || ::GetLastError() == ERROR_ALREADY_EXISTS || !Map())
		{
			return false;
		}
		if (!CreateSignal(Request, Base + L".request", false) || !CreateSignal(Reply, Base + L".reply", false) ||
			!CreateSignal(Stop, Base + L".stop", true))
		{
			return false;
		}
		::_InterlockedExchange(&Control()->Version, ProtocolVersion);
		return true;
	}

	bool Open(const wchar_t* Name)
	{
		Reset();
		const std::wstring Base(Name);
		Mapping.Reset(::OpenFileMappingW(FILE_MAP_WRITE, false, (Base + L".data").c_str()));
		if (!Mapping || !Map() || ::_InterlockedCompareExchange(&Control()->Version, 0, 0) != ProtocolVersion)
		{
			return false;
		}
		constexpr DWORD EventAccess = SYNCHRONIZE | EVENT_MODIFY_STATE;
		Request.Reset(::OpenEventW(EventAccess, false, (Base + L".request").c_str()));
		Reply.Reset(::OpenEventW(EventAccess, false, (Base + L".reply").c_str()));
		Stop.Reset(::OpenEventW(EventAccess, false, (Base + L".stop").c_str()));
		return Request && Reply && Stop;
	}

	void Reset()
	{
		if (View)
		{
			::UnmapViewOfFile(View);
			View = nullptr;
		}
		Mapping.Reset();
		Request.Reset();
		Reply.Reset();
		Stop.Reset();
	}

	bool WriteRequest(const char* Bytes, size_t Size, LONG Sequence)
	{
		return Write(Control()->Request, View + DataOffset, Bytes, Size, Sequence, Request.Get());
	}

	bool WriteReply(const char* Bytes, size_t Size, LONG Sequence)
	{
		return Write(Control()->Reply, View + DataOffset + MaxMessageBytes, Bytes, Size, Sequence, Reply.Get());
	}

	bool ReadRequest(std::string& Bytes, LONG& Sequence)
	{
		return Read(Control()->Request, View + DataOffset, Bytes, Sequence);
	}

	bool ReadReply(std::string& Bytes, LONG& Sequence)
	{
		return Read(Control()->Reply, View + DataOffset + MaxMessageBytes, Bytes, Sequence);
	}

	DWORD WaitForRequest() const
	{
		const HANDLE Events[] = {Stop.Get(), Request.Get()};
		return ::WaitForMultipleObjects(2, Events, false, INFINITE);
	}

	DWORD WaitForReply(HANDLE Process, DWORD TimeoutMs) const
	{
		const HANDLE Events[] = {Process, Reply.Get()};
		return ::WaitForMultipleObjects(2, Events, false, TimeoutMs);
	}

	void RequestStop() const
	{
		if (Stop)
		{
			::SetEvent(Stop.Get());
		}
	}

	bool ProvideCloneSignals(HANDLE Process)
	{
		return DuplicateSignal(Process, Request.Get(), &Control()->ClonedRequest) &&
			DuplicateSignal(Process, Reply.Get(), &Control()->ClonedReply) &&
			DuplicateSignal(Process, Stop.Get(), &Control()->ClonedStop);
	}

	bool TakeCloneSignals()
	{
		// The suspended clone sees the shared view at the same address. The
		// template's handle values belong to its handle table. Use only the
		// handles explicitly duplicated into this child before it was resumed.
		Mapping.Release();
		Request.Release();
		Reply.Release();
		Stop.Release();
		Request.Reset(::_InterlockedCompareExchangePointer(&Control()->ClonedRequest, nullptr, nullptr));
		Reply.Reset(::_InterlockedCompareExchangePointer(&Control()->ClonedReply, nullptr, nullptr));
		Stop.Reset(::_InterlockedCompareExchangePointer(&Control()->ClonedStop, nullptr, nullptr));
		return Request && Reply && Stop;
	}

private:
	static bool DuplicateSignal(HANDLE Process, HANDLE Event, void* volatile* Handle)
	{
		HANDLE ChildHandle = nullptr;
		if (!::DuplicateHandle(::GetCurrentProcess(), Event, Process, &ChildHandle, 0, false, DUPLICATE_SAME_ACCESS))
		{
			return false;
		}
		::_InterlockedExchangePointer(Handle, ChildHandle);
		return true;
	}

	static bool CreateSignal(FHandle& Event, const std::wstring& Name, bool ManualReset)
	{
		Event.Reset(::CreateEventW(nullptr, ManualReset, false, Name.c_str()));
		return Event && ::GetLastError() != ERROR_ALREADY_EXISTS;
	}

	FControl* Control() { return reinterpret_cast<FControl*>(View); }

	bool Map()
	{
		View = static_cast<char*>(::MapViewOfFile(Mapping.Get(), FILE_MAP_WRITE, 0, 0, MappingBytes));
		return View && Commit(View, sizeof(FControl));
	}

	static bool Commit(char* Address, size_t Size)
	{
		return ::VirtualAlloc(Address, Size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
	}

	static bool Write(FMessage& Message, char* Destination, const char* Bytes, size_t Size, LONG Sequence, HANDLE Event)
	{
		if (Size == 0 || Size > MaxMessageBytes || !Commit(Destination, Size))
		{
			return false;
		}
		std::memcpy(Destination, Bytes, Size);
		::_InterlockedExchange(&Message.Sequence, Sequence);
		::_InterlockedExchange(&Message.Size, static_cast<LONG>(Size));
		return !!::SetEvent(Event);
	}

	static bool Read(FMessage& Message, char* Source, std::string& Bytes, LONG& Sequence)
	{
		const LONG Size = ::_InterlockedCompareExchange(&Message.Size, 0, 0);
		if (Size <= 0 || static_cast<DWORD>(Size) > MaxMessageBytes || !Commit(Source, Size))
		{
			return false;
		}
		Sequence = ::_InterlockedCompareExchange(&Message.Sequence, 0, 0);
		Bytes.assign(Source, static_cast<size_t>(Size));
		return true;
	}

	FHandle Mapping;
	FHandle Request;
	FHandle Reply;
	FHandle Stop;
	char* View = nullptr;
};
}
