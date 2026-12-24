#include "clock.h"

#include <cstdio>
#include <cwchar>

namespace
{
	int64_t  g_t0 = 0;
	ULONGLONG g_t0Utc100ns = 0; // FILETIME of T0, in 100 ns units since 1601

	ULONGLONG ToUlong(const FILETIME& value)
	{
		return (static_cast<ULONGLONG>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
	}

	SYSTEMTIME ToSystemTime(ULONGLONG utc100ns)
	{
		FILETIME value;
		value.dwLowDateTime = static_cast<DWORD>(utc100ns & 0xFFFFFFFFull);
		value.dwHighDateTime = static_cast<DWORD>(utc100ns >> 32);
		SYSTEMTIME result = {};
		::FileTimeToSystemTime(&value, &result);
		return result;
	}
}

namespace Clock
{
	void SetT0(int64_t ticks, const FILETIME& utc)
	{
		g_t0 = ticks;
		g_t0Utc100ns = ToUlong(utc);
	}

	int64_t T0()
	{
		return g_t0;
	}

	void FormatUtc(int64_t ticks, char* out, size_t size)
	{
		const ULONGLONG at = g_t0Utc100ns + static_cast<ULONGLONG>(SinceT0Us(ticks) * 10);
		const SYSTEMTIME time = ToSystemTime(at);
		std::snprintf(out, size, "%02u:%02u:%02u", time.wHour, time.wMinute, time.wSecond);
	}

	void FormatT0Iso(char* out, size_t size)
	{
		const SYSTEMTIME time = ToSystemTime(g_t0Utc100ns);
		std::snprintf(out, size, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ", time.wYear, time.wMonth, time.wDay,
			time.wHour, time.wMinute, time.wSecond, time.wMilliseconds);
	}

	void FormatT0FileStamp(wchar_t* out, size_t size)
	{
		const SYSTEMTIME time = ToSystemTime(g_t0Utc100ns);
		std::swprintf(out, size, L"%04u.%02u.%02u-%02u.%02u.%02u", time.wYear, time.wMonth, time.wDay,
			time.wHour, time.wMinute, time.wSecond);
	}
}
