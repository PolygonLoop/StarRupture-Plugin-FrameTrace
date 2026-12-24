#pragma once

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <cstdint>

// One time base for everything the plugin records: the performance counter, and microseconds
// since the session started (T0). The session file's header gives T0 as a UTC time, so the
// report can print the same UTC times StarRupture.log uses in its brackets.
namespace Clock
{
	inline int64_t Now()
	{
		LARGE_INTEGER value;
		::QueryPerformanceCounter(&value);
		return value.QuadPart;
	}

	inline int64_t Frequency()
	{
		static const int64_t frequency = []
		{
			LARGE_INTEGER value;
			::QueryPerformanceFrequency(&value);
			return value.QuadPart > 0 ? value.QuadPart : 1;
		}();
		return frequency;
	}

	inline int64_t TicksToUs(int64_t ticks)
	{
		// Split to avoid overflowing 64 bits with large tick counts.
		const int64_t frequency = Frequency();
		return (ticks / frequency) * 1000000 + (ticks % frequency) * 1000000 / frequency;
	}

	inline double TicksToMs(int64_t ticks)
	{
		return static_cast<double>(ticks) * 1000.0 / static_cast<double>(Frequency());
	}

	inline int64_t MsToTicks(double ms)
	{
		return static_cast<int64_t>(ms * static_cast<double>(Frequency()) / 1000.0);
	}

	// Session start, set once by the collector.
	void SetT0(int64_t ticks, const FILETIME& utc);
	int64_t T0();

	// Microseconds since T0.
	inline int64_t SinceT0Us(int64_t ticks)
	{
		return TicksToUs(ticks - T0());
	}

	// "07:20:15" (UTC) for a performance-counter time, for log lines.
	void FormatUtc(int64_t ticks, char* out, size_t size);

	// "2026-12-24T07:20:15.123Z" for T0, for the session file header.
	void FormatT0Iso(char* out, size_t size);

	// "2026.12.24-07.20.15" (UTC) for T0, for file names; the game's own log uses this form.
	void FormatT0FileStamp(wchar_t* out, size_t size);
}
