#pragma once

#include <windows.h>
#include <sddl.h>
#include <memory>
#include <utility>

namespace vdd
{
class ObjectSecurity
{
public:
	ObjectSecurity() = default;
	ObjectSecurity(const ObjectSecurity&) = delete;
	ObjectSecurity& operator=(const ObjectSecurity&) = delete;
	~ObjectSecurity()
	{
		if (m_attributes.lpSecurityDescriptor)
			LocalFree(m_attributes.lpSecurityDescriptor);
	}

	bool Init(LPCWSTR sddl)
	{
		return ConvertStringSecurityDescriptorToSecurityDescriptorW(
			sddl, SDDL_REVISION_1, &m_attributes.lpSecurityDescriptor, nullptr) != FALSE;
	}

	SECURITY_ATTRIBUTES* Get() { return &m_attributes; }

private:
	SECURITY_ATTRIBUTES m_attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
};

struct ChannelResult
{
	const char* failure;
	DWORD error;
	bool existing;
};

// Only owns transport resources. Payload initialization and synchronization
// belong to the publisher (frame and cursor use different sequence protocols).
template<class T>
class SharedMetadataChannel
{
	struct Close { void operator()(HANDLE h) const { CloseHandle(h); } };
	struct Unmap { void operator()(T* p) const { UnmapViewOfFile(p); } };
	std::unique_ptr<void, Close> m_mapping;
	std::unique_ptr<void, Close> m_ready;
	std::unique_ptr<T, Unmap> m_view;

public:
	T* View() const { return m_view.get(); }
	HANDLE Mapping() const { return m_mapping.get(); }
	HANDLE Ready() const { return m_ready.get(); }
	bool Notify() const { return SetEvent(Ready()) != FALSE; }

	ChannelResult Open(LPCWSTR mappingName, LPCWSTR readyName,
	                   LPCWSTR mappingAcl, LPCWSTR readyAcl, DWORD bytes = sizeof(T))
	{
		if (View() || bytes < sizeof(T))
			return {"Open", ERROR_INVALID_PARAMETER, false};

		ObjectSecurity mappingSecurity, readySecurity;
		if (!mappingSecurity.Init(mappingAcl) || !readySecurity.Init(readyAcl))
			return {"SDDL", GetLastError(), false};

		SharedMetadataChannel pending;
		SetLastError(ERROR_SUCCESS);
		HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, mappingSecurity.Get(),
		                                    PAGE_READWRITE, 0, bytes, mappingName);
		const DWORD status = GetLastError();
		if (!mapping)
			return {"CreateFileMappingW", status, false};
		pending.m_mapping.reset(mapping);

		auto view = static_cast<T*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, bytes));
		if (!view)
			return {"MapViewOfFile", GetLastError(), false};
		pending.m_view.reset(view);

		HANDLE ready = CreateEventW(readySecurity.Get(), FALSE, FALSE, readyName);
		if (!ready)
			return {"CreateEventW", GetLastError(), false};
		pending.m_ready.reset(ready);

		*this = std::move(pending);
		return {nullptr, ERROR_SUCCESS, status == ERROR_ALREADY_EXISTS};
	}

	void Reset()
	{
		m_view.reset();
		m_ready.reset();
		m_mapping.reset();
	}
};
}
