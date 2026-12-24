#include "collector.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <psapi.h>
#include <share.h>
#include <tlhelp32.h>
#include <winternl.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "clock.h"
#include "gpu_memory.h"
#include "plugin_helpers.h"
#include "spsc_ring.h"
#include "unwinder.h"

#ifdef _MSC_VER
#define FT_TRY __try
#define FT_EXCEPT __except (EXCEPTION_EXECUTE_HANDLER)
#else
#define FT_TRY if (true)
#define FT_EXCEPT else
#endif

/*
 * HOW IT WORKS
 * ------------
 * Game thread (OnGameTick, once per frame): reads the clock and its own CPU time, pushes one
 * FrameRecord onto a lock-free queue. Nothing else runs on the game thread.
 *
 * Collector thread (everything else), in a loop:
 *   - frames: every frame goes to the session file; summaries, slow frames and drops are
 *     worked out here and logged.
 *   - sampler (SampleGameThread): suspends the game thread for a moment, copies its registers and
 *     the top of its stack, resumes it, then walks the copy (unwinder.cpp). Between suspend and
 *     resume it calls only SuspendThread, GetThreadContext, a memcpy and ResumeThread: no memory
 *     allocation, no logging, no locks, so it can't wait on something the suspended thread holds.
 *     Samples sit in a ring; those inside a slow frame are written to the file once the frame
 *     ends, plus every Nth sample as a baseline of normal play.
 *   - threads (TrackThreads): CPU time of every thread in the game, by name, every 100 ms.
 *   - memory (TrackMemory): process memory, page faults and VRAM, every second.
 *   - markers from the key bind or console.
 *
 * The session file is plain text, one record per line (format below); tools/frametrace_report.py
 * turns it into a report, with function names from the game's PDB on your own disk.
 *
 * SESSION FILE FORMAT (version 1). Times (t) are microseconds since the session started; the H
 * line gives that start as UTC.
 *   H key=value ...                         header
 *   M <index> <base> <size> <stamp> <name>  a module (hex base/size/stamp), as first seen
 *   N <tid> <name>                          a thread's name (the game thread is "GameThread")
 *   F <frame> <t_end> <duration> <gt_cpu>   one frame; game-thread CPU in that frame (us)
 *   S <t> <b|s> <frame> <addr> ...          a game-thread stack sample, innermost first;
 *                                           b = baseline, s = inside slow frame <frame>;
 *                                           addr = <module>+<rva hex>, or ?<absolute hex>
 *   T <t> <tid>=<cpu_us> ...                CPU time per thread over the last ~100 ms
 *   R <t> ws=<MB> priv=<MB> pf=<n> vram=<MB> budget=<MB>   memory, every second
 *   K <t> <source> <text>                   a marker
 *   D <t> start|end <details>               a drop (the same as the log lines)
 */

namespace
{
	// ---------------------------------------------------------------- shared with the game thread

	struct FrameRecord
	{
		uint64_t index;
		int64_t  endTicks;
		int64_t  durationTicks;
		uint64_t gameThreadCpu100ns;
	};

	SpscRing<FrameRecord, 16384> g_frames;
	std::atomic<uint64_t> g_framesLost{ 0 };
	std::atomic<DWORD> g_gameThreadId{ 0 };
	std::atomic<bool> g_running{ false };

	uint64_t ThreadCpu100ns(HANDLE thread)
	{
		FILETIME creation, exit, kernel, user;
		if (!::GetThreadTimes(thread, &creation, &exit, &kernel, &user))
		{
			return 0;
		}
		const uint64_t k = (static_cast<uint64_t>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
		const uint64_t u = (static_cast<uint64_t>(user.dwHighDateTime) << 32) | user.dwLowDateTime;
		return k + u;
	}

	// ---------------------------------------------------------------- collector state

	Collector::Settings g_settings;
	std::string g_version;
	HANDLE g_thread = nullptr;
	std::atomic<bool> g_stopRequested{ false };

	FILE* g_file = nullptr;
	wchar_t g_fileName[64] = {};

	Unwinder::ModuleTable g_modules;
	int64_t g_nextModuleRefresh = 0;

	// Sampler
	constexpr int kMaxDepth = 64;
	constexpr size_t kSampleRing = 4096; // ~16 s at 250 samples/s
	constexpr size_t kStackCopyBytes = 128 * 1024;

	struct Sample
	{
		int64_t  ticks;
		int      depth;
		bool     writtenAsSlow;
		uint64_t pcs[kMaxDepth];
	};

	Sample   g_samples[kSampleRing];
	uint64_t g_samplesTaken = 0;
	uint64_t g_samplesFailed = 0;
	uint8_t  g_stackCopy[kStackCopyBytes];
	alignas(16) CONTEXT g_context;
	HANDLE   g_gameThread = nullptr;
	uint64_t g_stackBase = 0;
	int64_t  g_pauseTicksTotal = 0;
	int64_t  g_pauseTicksMax = 0;

	// Threads
	struct ThreadEntry
	{
		DWORD tid = 0;
		HANDLE handle = nullptr;
		uint64_t lastCpu = 0;
		std::string name;
		int nameTries = 0;
		uint64_t periodCpu100ns = 0;
		uint64_t dropCpu100ns = 0;
		uint64_t liveCpu100ns = 0; // since the last overlay update (about 1 s)
		uint64_t abCpu100ns = 0;   // in the current Baseline/Measure window
		bool seen = false;
	};
	std::vector<ThreadEntry> g_threads;
	using GetThreadDescription_t = HRESULT(WINAPI*)(HANDLE, PWSTR*);
	GetThreadDescription_t g_getThreadDescription = nullptr;

	// Memory
	uint64_t g_lastPageFaults = 0;
	uint64_t g_wsMB = 0, g_privMB = 0, g_vramMB = 0, g_budgetMB = 0, g_peakVramMB = 0;
	bool g_haveVram = false;

	// Frames: summary period
	struct Period
	{
		std::vector<float> frameMs;
		double totalMs = 0;
		double gameThreadCpuMs = 0;
		int slow = 0;
		int slowLogged = 0;
		float worstMs = 0;
		int64_t startTicks = 0;
	};
	Period g_period;

	// Frames: drops (the last second, rolling)
	struct WindowFrame
	{
		int64_t endTicks;
		int64_t durationTicks;
		double gameThreadMs;
	};
	std::deque<WindowFrame> g_window;
	int64_t g_windowTicks = 0;
	struct Drop
	{
		bool active = false;
		int64_t startTicks = 0;
		uint64_t frames = 0;
		double totalMs = 0;
		double gameThreadCpuMs = 0;
		float worstMs = 0;
		uint64_t startVramMB = 0, startWsMB = 0;
		int markers = 0;
	};
	Drop g_drop;
	int g_dropCount = 0;
	int64_t g_aboveSinceTicks = 0;

	// Session totals
	uint64_t g_totalFrames = 0;
	uint64_t g_totalSlow = 0;
	double g_totalMs = 0;
	uint64_t g_lastFrameIndex = 0;

	// Markers (from the game thread, the console thread or a key handler)
	std::mutex g_markerMutex;
	struct PendingMarker
	{
		int64_t ticks;
		std::string source;
		std::string text;
	};
	std::vector<PendingMarker> g_pendingMarkers;
	int g_markerCount = 0;

	// Status for the console (written by the collector, read by the console thread)
	std::mutex g_statusMutex;
	struct Status
	{
		double lastSecondFps = 0;
		bool inDrop = false;
		int drops = 0;
		uint64_t slowFrames = 0;
		uint64_t samples = 0;
		double avgPauseUs = 0;
		double maxPauseUs = 0;
		uint64_t vramMB = 0, budgetMB = 0, wsMB = 0;
		uint64_t framesLost = 0;
	} g_status;

	// ---------------------------------------------------------------- forward declarations

	bool AbActive();
	void AbOnFrame(int64_t endTicks, float ms);
	void AbOnMemory();
	void AbOnGpu();

	// ---------------------------------------------------------------- file

	void WriteLine(const char* format, ...)
	{
		if (!g_file)
		{
			return;
		}
		va_list args;
		va_start(args, format);
		std::vfprintf(g_file, format, args);
		va_end(args);
		std::fputc('\n', g_file);
	}

	std::wstring LogsFolder()
	{
		wchar_t exe[MAX_PATH * 2] = {};
		::GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
		std::wstring dir(exe);
		const size_t slash = dir.find_last_of(L"\\/");
		dir = slash == std::wstring::npos ? L"." : dir.substr(0, slash);
		return dir + L"\\ModLoader\\Logs";
	}

	// Deletes the oldest FrameTrace-*.txt files so at most keep-1 remain before the new one.
	void PruneOldSessions(const std::wstring& folder, int keep)
	{
		if (keep <= 0)
		{
			return;
		}
		std::vector<std::wstring> names;
		WIN32_FIND_DATAW data;
		HANDLE find = ::FindFirstFileW((folder + L"\\FrameTrace-*.txt").c_str(), &data);
		if (find != INVALID_HANDLE_VALUE)
		{
			do
			{
				names.emplace_back(data.cFileName);
			} while (::FindNextFileW(find, &data));
			::FindClose(find);
		}
		std::sort(names.begin(), names.end()); // the UTC stamp in the name sorts by age
		int removed = 0;
		while (static_cast<int>(names.size()) > keep - 1)
		{
			if (::DeleteFileW((folder + L"\\" + names.front()).c_str()))
			{
				++removed;
			}
			names.erase(names.begin());
		}
		if (removed > 0)
		{
			LOG_INFO("Removed %d old session file(s) (KeepSessions=%d)", removed, keep);
		}
	}

	// ---------------------------------------------------------------- modules

	void WriteNewModules(const std::vector<const Unwinder::Module*>& added)
	{
		for (const Unwinder::Module* module : added)
		{
			WriteLine("M %d %llx %x %x %s", module->index, static_cast<unsigned long long>(module->base),
				module->imageSize, module->timeDateStamp, module->name);
		}
	}

	void RefreshModules()
	{
		std::vector<const Unwinder::Module*> added;
		g_modules.Refresh(added);
		WriteNewModules(added);
	}

	// ---------------------------------------------------------------- sampler

	// Copies the suspended thread's stack. No C++ objects here, so MSVC allows __try.
	size_t CopyStack(uint64_t from, size_t bytes)
	{
		FT_TRY
		{
			std::memcpy(g_stackCopy, reinterpret_cast<const void*>(from), bytes);
			return bytes;
		}
		FT_EXCEPT
		{
			return 0;
		}
	}

	bool OpenGameThread(DWORD tid)
	{
		g_gameThread = ::OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
		if (!g_gameThread)
		{
			LOG_WARN("Sampler off: could not open the game thread (error %lu)", ::GetLastError());
			return false;
		}

		// The stack's upper end, from the thread's TEB (NT_TIB.StackBase), read now, not while
		// the thread is suspended.
		struct ThreadBasicInformation
		{
			NTSTATUS ExitStatus;
			PVOID TebBaseAddress;
			HANDLE UniqueProcess;
			HANDLE UniqueThread;
			ULONG_PTR AffinityMask;
			LONG Priority;
			LONG BasePriority;
		} info = {};
		using NtQueryInformationThread_t = NTSTATUS(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
		const auto query = reinterpret_cast<NtQueryInformationThread_t>(
			::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
		if (!query || query(g_gameThread, 0 /*ThreadBasicInformation*/, &info, sizeof(info), nullptr) < 0
			|| !info.TebBaseAddress)
		{
			LOG_WARN("Sampler off: could not find the game thread's stack");
			::CloseHandle(g_gameThread);
			g_gameThread = nullptr;
			return false;
		}
		g_stackBase = reinterpret_cast<uint64_t>(reinterpret_cast<const NT_TIB*>(info.TebBaseAddress)->StackBase);
		if (g_stackBase == 0)
		{
			LOG_WARN("Sampler off: the game thread's stack base reads as zero");
			::CloseHandle(g_gameThread);
			g_gameThread = nullptr;
			return false;
		}
		return true;
	}

	void WriteSample(const Sample& sample, char kind, uint64_t frame)
	{
		if (!g_file)
		{
			return;
		}
		std::fprintf(g_file, "S %lld %c %llu", static_cast<long long>(Clock::SinceT0Us(sample.ticks)), kind,
			static_cast<unsigned long long>(frame));
		for (int i = 0; i < sample.depth; ++i)
		{
			const uint64_t pc = sample.pcs[i];
			const Unwinder::Module* module = g_modules.Find(pc);
			if (module)
			{
				std::fprintf(g_file, " %d+%llx", module->index, static_cast<unsigned long long>(pc - module->base));
			}
			else
			{
				std::fprintf(g_file, " ?%llx", static_cast<unsigned long long>(pc));
			}
		}
		std::fputc('\n', g_file);
	}

	void TakeSample(int64_t now)
	{
		const int64_t before = Clock::Now();
		if (::SuspendThread(g_gameThread) == static_cast<DWORD>(-1))
		{
			++g_samplesFailed;
			return;
		}
		// ---- the game thread is stopped: only GetThreadContext and a memcpy until ResumeThread ----
		g_context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
		const BOOL haveContext = ::GetThreadContext(g_gameThread, &g_context);
		size_t copied = 0;
		if (haveContext && g_context.Rsp < g_stackBase && g_stackBase - g_context.Rsp < (64ull << 20))
		{
			const size_t available = static_cast<size_t>(g_stackBase - g_context.Rsp);
			copied = CopyStack(g_context.Rsp, available < kStackCopyBytes ? available : kStackCopyBytes);
		}
		::ResumeThread(g_gameThread);
		// ---- running again ----
		const int64_t after = Clock::Now();
		const int64_t pause = after - before;
		g_pauseTicksTotal += pause;
		g_pauseTicksMax = (std::max)(g_pauseTicksMax, pause);

		if (!haveContext)
		{
			++g_samplesFailed;
			return;
		}

		Sample& sample = g_samples[g_samplesTaken % kSampleRing];
		++g_samplesTaken;
		sample.ticks = before + pause / 2;
		sample.writtenAsSlow = false;
		Unwinder::StackCopy stack;
		stack.base = g_context.Rsp;
		stack.size = copied;
		stack.data = g_stackCopy;
		sample.depth = Unwinder::Walk(g_modules, g_context, stack, sample.pcs, g_settings.stackDepth);

		// An address in no known module: a module loaded since the last refresh.
		if (!g_modules.Find(sample.pcs[0]) && now >= g_nextModuleRefresh)
		{
			RefreshModules();
			g_nextModuleRefresh = now + Clock::Frequency(); // at most once a second this way
		}

		if (g_settings.baselineEvery > 0 && g_samplesTaken % static_cast<uint64_t>(g_settings.baselineEvery) == 0)
		{
			WriteSample(sample, 'b', 0);
		}
	}

	// The samples taken during a slow frame, written once the frame has ended.
	void WriteSlowFrameSamples(const FrameRecord& frame)
	{
		const int64_t start = frame.endTicks - frame.durationTicks;
		const uint64_t available = (std::min)(g_samplesTaken, static_cast<uint64_t>(kSampleRing));
		for (uint64_t i = g_samplesTaken - available; i < g_samplesTaken; ++i)
		{
			Sample& sample = g_samples[i % kSampleRing];
			if (!sample.writtenAsSlow && sample.ticks >= start && sample.ticks <= frame.endTicks)
			{
				WriteSample(sample, 's', frame.index);
				sample.writtenAsSlow = true;
			}
		}
	}

	// ---------------------------------------------------------------- threads

	std::string ReadThreadName(HANDLE handle)
	{
		if (!g_getThreadDescription)
		{
			return {};
		}
		PWSTR wide = nullptr;
		if (FAILED(g_getThreadDescription(handle, &wide)) || !wide)
		{
			return {};
		}
		char name[128] = {};
		::WideCharToMultiByte(CP_UTF8, 0, wide, -1, name, sizeof(name) - 1, nullptr, nullptr);
		::LocalFree(wide);
		return name;
	}

	void RefreshThreadList()
	{
		HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
		if (snapshot == INVALID_HANDLE_VALUE)
		{
			return;
		}
		const DWORD pid = ::GetCurrentProcessId();
		const DWORD gameThread = g_gameThreadId.load();
		for (ThreadEntry& entry : g_threads)
		{
			entry.seen = false;
		}

		THREADENTRY32 te = {};
		te.dwSize = sizeof(te);
		for (BOOL more = ::Thread32First(snapshot, &te); more; more = ::Thread32Next(snapshot, &te))
		{
			if (te.th32OwnerProcessID != pid)
			{
				continue;
			}
			auto it = std::find_if(g_threads.begin(), g_threads.end(),
				[&](const ThreadEntry& entry) { return entry.tid == te.th32ThreadID; });
			if (it == g_threads.end())
			{
				ThreadEntry entry;
				entry.tid = te.th32ThreadID;
				entry.handle = ::OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
				if (!entry.handle)
				{
					continue;
				}
				entry.lastCpu = ThreadCpu100ns(entry.handle);
				g_threads.push_back(entry);
				it = g_threads.end() - 1;
			}
			it->seen = true;

			// Names can be set after a thread starts: retry a few times while it has none.
			if (it->name.empty() && it->nameTries < 5)
			{
				++it->nameTries;
				std::string name = it->tid == gameThread ? std::string("GameThread") : ReadThreadName(it->handle);
				if (!name.empty())
				{
					for (char& c : name)
					{
						if (c == '\n' || c == '\r')
						{
							c = ' ';
						}
					}
					it->name = name;
					WriteLine("N %lu %s", static_cast<unsigned long>(it->tid), name.c_str());
				}
			}
		}
		::CloseHandle(snapshot);

		for (auto it = g_threads.begin(); it != g_threads.end();)
		{
			if (!it->seen)
			{
				::CloseHandle(it->handle);
				it = g_threads.erase(it);
			}
			else
			{
				++it;
			}
		}
	}

	void SweepThreads(int64_t now)
	{
		if (!g_file)
		{
			return;
		}
		bool any = false;
		for (ThreadEntry& entry : g_threads)
		{
			const uint64_t cpu = ThreadCpu100ns(entry.handle);
			const uint64_t delta = cpu > entry.lastCpu ? cpu - entry.lastCpu : 0;
			entry.lastCpu = cpu;
			if (delta == 0)
			{
				continue;
			}
			entry.periodCpu100ns += delta;
			entry.liveCpu100ns += delta;
			if (g_drop.active)
			{
				entry.dropCpu100ns += delta;
			}
			if (AbActive())
			{
				entry.abCpu100ns += delta;
			}
			if (!any)
			{
				std::fprintf(g_file, "T %lld", static_cast<long long>(Clock::SinceT0Us(now)));
				any = true;
			}
			std::fprintf(g_file, " %lu=%llu", static_cast<unsigned long>(entry.tid),
				static_cast<unsigned long long>(delta / 10));
		}
		if (any)
		{
			std::fputc('\n', g_file);
		}
	}

	const char* ThreadLabel(const ThreadEntry& entry, char* buffer, size_t size)
	{
		if (!entry.name.empty())
		{
			return entry.name.c_str();
		}
		std::snprintf(buffer, size, "thread %lu", static_cast<unsigned long>(entry.tid));
		return buffer;
	}

	// "GameThread 94%, RenderThread 1 31%, ..." for the busiest threads over `wallMs`.
	void BusiestThreads(bool fromDrop, double wallMs, char* out, size_t size)
	{
		out[0] = '\0';
		if (wallMs <= 0)
		{
			return;
		}
		std::vector<const ThreadEntry*> sorted;
		for (const ThreadEntry& entry : g_threads)
		{
			sorted.push_back(&entry);
		}
		std::sort(sorted.begin(), sorted.end(), [&](const ThreadEntry* a, const ThreadEntry* b)
		{
			return (fromDrop ? a->dropCpu100ns : a->periodCpu100ns) > (fromDrop ? b->dropCpu100ns : b->periodCpu100ns);
		});
		size_t used = 0;
		int shown = 0;
		for (const ThreadEntry* entry : sorted)
		{
			const double cpuMs = static_cast<double>(fromDrop ? entry->dropCpu100ns : entry->periodCpu100ns) / 10000.0;
			const double percent = cpuMs * 100.0 / wallMs;
			if (shown >= 4 || percent < 2.0)
			{
				break;
			}
			char label[48];
			const int written = std::snprintf(out + used, size - used, "%s%s %.0f%%", shown ? ", " : "",
				ThreadLabel(*entry, label, sizeof(label)), percent);
			if (written < 0 || used + written >= size)
			{
				break;
			}
			used += written;
			++shown;
		}
		if (shown == 0)
		{
			std::snprintf(out, size, "no thread above 2%%");
		}
	}

	// ---------------------------------------------------------------- memory

	void SampleMemory(int64_t now)
	{
		PROCESS_MEMORY_COUNTERS_EX counters = {};
		counters.cb = sizeof(counters);
		if (::K32GetProcessMemoryInfo(::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)))
		{
			g_wsMB = counters.WorkingSetSize >> 20;
			g_privMB = counters.PrivateUsage >> 20;
		}
		const uint64_t faults = counters.PageFaultCount;
		const uint64_t faultDelta = faults >= g_lastPageFaults ? faults - g_lastPageFaults : 0;
		g_lastPageFaults = faults;

		uint64_t usage = 0;
		uint64_t budget = 0;
		g_haveVram = GpuMemory::Query(usage, budget);
		if (g_haveVram)
		{
			g_vramMB = usage >> 20;
			g_budgetMB = budget >> 20;
			g_peakVramMB = (std::max)(g_peakVramMB, g_vramMB);
		}
		AbOnMemory();
		WriteLine("R %lld ws=%llu priv=%llu pf=%llu vram=%llu budget=%llu",
			static_cast<long long>(Clock::SinceT0Us(now)),
			static_cast<unsigned long long>(g_wsMB), static_cast<unsigned long long>(g_privMB),
			static_cast<unsigned long long>(faultDelta),
			static_cast<unsigned long long>(g_haveVram ? g_vramMB : 0),
			static_cast<unsigned long long>(g_haveVram ? g_budgetMB : 0));
	}

	void MemoryText(char* out, size_t size)
	{
		if (!g_settings.trackMemory)
		{
			out[0] = '\0';
			return;
		}
		if (g_haveVram)
		{
			std::snprintf(out, size, " | memory %.1f GB, VRAM %.1f / %.1f GB", g_wsMB / 1024.0, g_vramMB / 1024.0, g_budgetMB / 1024.0);
		}
		else
		{
			std::snprintf(out, size, " | memory %.1f GB", g_wsMB / 1024.0);
		}
	}

	// ---------------------------------------------------------------- sidecar (GPU and VM numbers)

	// tools/frametrace_sidecar.py, run on the Linux side, writes one line of current numbers to
	// ModLoader\Logs\FrameTraceGpu.live every half second (GPU from nvidia-smi, steal and I/O wait
	// from the VM's /proc/stat). Inside the game, GPU load is otherwise unavailable under Proton.
	struct GpuSample
	{
		bool fresh = false;
		double util = -1, memUtil = -1, vramUsedMB = -1, vramTotalMB = -1, clockMHz = -1, memClockMHz = -1;
		double tempC = -1, powerW = -1, powerLimitW = -1, steal = -1, iowait = -1;
		unsigned long long throttle = 0;
		bool haveThrottle = false;
	};
	GpuSample g_gpu;
	bool g_sidecarSeen = false;

	double UnixNow()
	{
		FILETIME now;
		::GetSystemTimeAsFileTime(&now);
		const ULONGLONG value = (static_cast<ULONGLONG>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
		return static_cast<double>(value - 116444736000000000ull) / 1e7;
	}

	void ReadSidecar(int64_t now)
	{
		g_gpu = GpuSample();
		static const std::wstring path = LogsFolder() + L"\\FrameTraceGpu.live";
		HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr, OPEN_EXISTING, 0, nullptr);
		if (file == INVALID_HANDLE_VALUE)
		{
			return;
		}
		char text[1024] = {};
		DWORD read = 0;
		::ReadFile(file, text, sizeof(text) - 1, &read, nullptr);
		::CloseHandle(file);
		text[read] = '\0';

		double stamp = -1;
		char* context = nullptr;
		for (char* token = strtok_s(text, " \r\n", &context); token; token = strtok_s(nullptr, " \r\n", &context))
		{
			char* equals = std::strchr(token, '=');
			if (!equals)
			{
				continue;
			}
			*equals = '\0';
			const char* key = token;
			const char* value = equals + 1;
			const double number = std::strtod(value, nullptr);
			if (std::strcmp(key, "t_unix") == 0) stamp = number;
			else if (std::strcmp(key, "util") == 0) g_gpu.util = number;
			else if (std::strcmp(key, "memutil") == 0) g_gpu.memUtil = number;
			else if (std::strcmp(key, "vram_used") == 0) g_gpu.vramUsedMB = number;
			else if (std::strcmp(key, "vram_total") == 0) g_gpu.vramTotalMB = number;
			else if (std::strcmp(key, "clk") == 0) g_gpu.clockMHz = number;
			else if (std::strcmp(key, "memclk") == 0) g_gpu.memClockMHz = number;
			else if (std::strcmp(key, "temp") == 0) g_gpu.tempC = number;
			else if (std::strcmp(key, "power") == 0) g_gpu.powerW = number;
			else if (std::strcmp(key, "plimit") == 0) g_gpu.powerLimitW = number;
			else if (std::strcmp(key, "steal") == 0) g_gpu.steal = number;
			else if (std::strcmp(key, "iowait") == 0) g_gpu.iowait = number;
			else if (std::strcmp(key, "throttle") == 0)
			{
				g_gpu.throttle = std::strtoull(value, nullptr, 0);
				g_gpu.haveThrottle = true;
			}
		}
		// Older than 3 s means the sidecar stopped (both clocks are the same machine's).
		if (stamp < 0 || std::fabs(UnixNow() - stamp) > 3.0)
		{
			g_gpu = GpuSample();
			return;
		}
		g_gpu.fresh = true;
		if (!g_sidecarSeen)
		{
			g_sidecarSeen = true;
			LOG_INFO("Sidecar data found: GPU load, clocks, temperature and power%s are now recorded",
				g_gpu.steal >= 0 ? ", plus VM steal time" : "");
		}
		WriteLine("G %lld util=%.0f memutil=%.0f vram=%.0f vramtotal=%.0f clk=%.0f memclk=%.0f temp=%.0f power=%.1f plimit=%.1f throttle=0x%llx steal=%.2f iowait=%.2f",
			static_cast<long long>(Clock::SinceT0Us(now)), g_gpu.util, g_gpu.memUtil, g_gpu.vramUsedMB, g_gpu.vramTotalMB,
			g_gpu.clockMHz, g_gpu.memClockMHz, g_gpu.tempC, g_gpu.powerW, g_gpu.powerLimitW,
			g_gpu.haveThrottle ? g_gpu.throttle : 0ull, g_gpu.steal, g_gpu.iowait);
	}

	// Throttle reasons (NVML's clock event reason bits), the ones that cost performance.
	void DescribeThrottle(unsigned long long bits, char* out, size_t size)
	{
		out[0] = '\0';
		struct Bit { unsigned long long mask; const char* name; };
		static const Bit bitNames[] = {
			{ 0x4, "power cap" }, { 0x8, "hardware slowdown" }, { 0x20, "thermal (driver)" },
			{ 0x40, "thermal (hardware)" }, { 0x80, "power brake" },
		};
		size_t used = 0;
		for (const Bit& bit : bitNames)
		{
			if (bits & bit.mask)
			{
				const int written = std::snprintf(out + used, size - used, "%s%s", used ? ", " : "", bit.name);
				if (written < 0 || used + written >= size)
				{
					break;
				}
				used += written;
			}
		}
	}

	// ---------------------------------------------------------------- live numbers for the overlay

	std::deque<std::pair<int64_t, float>> g_recent; // last 5 s of frames: (end ticks, ms)
	struct Live
	{
		double gt = 0, rt = 0, rhi = 0, other = 0;
		std::string otherName;
		int64_t lastTicks = 0;
	} g_live;
	std::mutex g_overlayMutex;
	Collector::OverlayData g_overlay;

	bool StartsWith(const std::string& text, const char* prefix)
	{
		return text.compare(0, std::strlen(prefix), prefix) == 0;
	}

	// Thread shares over the last second, and the sidecar, once a second.
	void UpdateLive(int64_t now)
	{
		const double wallMs = g_live.lastTicks ? Clock::TicksToMs(now - g_live.lastTicks) : 0;
		g_live.lastTicks = now;
		g_live.gt = g_live.rt = g_live.rhi = g_live.other = 0;
		g_live.otherName.clear();
		for (ThreadEntry& entry : g_threads)
		{
			const double percent = wallMs > 0 ? entry.liveCpu100ns / 10000.0 * 100.0 / wallMs : 0;
			entry.liveCpu100ns = 0;
			if (entry.name == "GameThread") g_live.gt += percent;
			else if (StartsWith(entry.name, "RenderThread")) g_live.rt += percent;
			else if (StartsWith(entry.name, "RHI")) g_live.rhi += percent;
			else if (percent > g_live.other && !StartsWith(entry.name, "StarFrameTrace"))
			{
				g_live.other = percent;
				g_live.otherName = entry.name.empty() ? "thread " + std::to_string(entry.tid) : entry.name;
			}
		}
		ReadSidecar(now);
		AbOnGpu();
	}

	// What most likely limits the frame rate right now. A guess, shown as one.
	void GuessLimit(double fps, char* out, size_t size)
	{
		if (g_live.gt >= 85) std::snprintf(out, size, "game thread (CPU): the game's own code");
		else if (g_live.rt >= 85) std::snprintf(out, size, "render thread (CPU)");
		else if (g_live.rhi >= 85) std::snprintf(out, size, "RHI thread (CPU, submitting to the GPU)");
		else if (g_gpu.fresh && g_gpu.util >= 90) std::snprintf(out, size, "GPU (load %.0f%%)", g_gpu.util);
		else if (g_haveVram && g_budgetMB && g_vramMB >= 0.95 * g_budgetMB) std::snprintf(out, size, "VRAM at its budget");
		else if (fps > 0 && std::fabs(1000.0 / fps - 16.67) < 0.6) std::snprintf(out, size, "a 60 fps cap or vsync (nothing is struggling)");
		else if (!g_gpu.fresh) std::snprintf(out, size, "unclear: CPU threads have room; GPU load unknown (start the sidecar)");
		else std::snprintf(out, size, "unclear: nothing is near its limit (waiting on disk or a lock?)");
	}

	void UpdateOverlay(int64_t now);

	// ---------------------------------------------------------------- settings A/B

	using SettingsMap = std::map<std::string, std::string>;

	struct AbWindow
	{
		bool active = false;
		Collector::AbKind kind = Collector::AbKind::Baseline;
		int64_t startTicks = 0, endTicks = 0;
		std::vector<float> frameMs;
		double vramSum = 0, vramMax = 0, wsSum = 0;
		int memCount = 0;
		double gpuUtilSum = 0, gpuClockSum = 0, gpuTempMax = -1, gpuPowerSum = 0, stealSum = 0;
		int gpuCount = 0, stealCount = 0;
		unsigned long long throttleSeen = 0;
		SettingsMap settings;
	};

	struct AbStats
	{
		bool valid = false;
		size_t frames = 0;
		double fps = 0, p99 = 0, worst = 0, vramMB = 0, vramMaxMB = 0, wsMB = 0, gt = 0, rt = 0, rhi = 0;
		double gpu = -1, gpuClock = -1, gpuTemp = -1, gpuPower = -1, steal = -1;
		unsigned long long throttle = 0;
	};

	AbWindow g_ab;
	AbStats g_baseline;
	SettingsMap g_baselineSettings;
	std::atomic<int> g_abRequest{ 0 }; // 0 none, 1 baseline, 2 measure
	std::mutex g_labelMutex;
	std::string g_pendingLabel;
	std::vector<Collector::AbResultView> g_abResults; // newest first, at most 5
	FILE* g_labFile = nullptr;
	wchar_t g_labFileName[64] = {};
	int g_measureCount = 0;

	bool AbActive()
	{
		return g_ab.active;
	}

	void AbOnFrame(int64_t endTicks, float ms)
	{
		g_recent.emplace_back(endTicks, ms);
		const int64_t keep = 5 * Clock::Frequency();
		while (!g_recent.empty() && endTicks - g_recent.front().first > keep)
		{
			g_recent.pop_front();
		}
		if (g_ab.active && endTicks >= g_ab.startTicks && endTicks <= g_ab.endTicks)
		{
			g_ab.frameMs.push_back(ms);
		}
	}

	void AbOnMemory()
	{
		if (!g_ab.active)
		{
			return;
		}
		if (g_haveVram)
		{
			g_ab.vramSum += static_cast<double>(g_vramMB);
			g_ab.vramMax = (std::max)(g_ab.vramMax, static_cast<double>(g_vramMB));
		}
		g_ab.wsSum += static_cast<double>(g_wsMB);
		++g_ab.memCount;
	}

	void AbOnGpu()
	{
		if (!g_ab.active || !g_gpu.fresh)
		{
			return;
		}
		if (g_gpu.util >= 0)
		{
			g_ab.gpuUtilSum += g_gpu.util;
			g_ab.gpuClockSum += (std::max)(0.0, g_gpu.clockMHz);
			g_ab.gpuPowerSum += (std::max)(0.0, g_gpu.powerW);
			g_ab.gpuTempMax = (std::max)(g_ab.gpuTempMax, g_gpu.tempC);
			++g_ab.gpuCount;
		}
		if (g_gpu.steal >= 0)
		{
			g_ab.stealSum += g_gpu.steal;
			++g_ab.stealCount;
		}
		g_ab.throttleSeen |= g_gpu.throttle;
	}

	// The game's GameUserSettings.ini. UE5 keeps it in Saved\Config\Windows; older engines used
	// WindowsNoEditor. Found once.
	const std::wstring& SettingsPath()
	{
		static std::wstring path;
		static bool searched = false;
		if (searched)
		{
			return path;
		}
		searched = true;
		wchar_t localAppData[MAX_PATH] = {};
		if (::GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) == 0)
		{
			LOG_WARN("A/B labels: LOCALAPPDATA is not set, so the game's settings file can't be found");
			return path;
		}
		for (const wchar_t* folder : { L"Windows", L"WindowsNoEditor" })
		{
			std::wstring candidate = std::wstring(localAppData) + L"\\StarRupture\\Saved\\Config\\" + folder + L"\\GameUserSettings.ini";
			if (::GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES)
			{
				path = candidate;
				LOG_INFO("A/B labels: watching StarRupture\\Saved\\Config\\%ls\\GameUserSettings.ini for setting changes", folder);
				return path;
			}
		}
		LOG_WARN("A/B labels: the game's GameUserSettings.ini was not found; label results with 'frametrace label <text>'");
		return path;
	}

	SettingsMap ReadSettings()
	{
		SettingsMap settings;
		const std::wstring& path = SettingsPath();
		if (path.empty())
		{
			return settings;
		}
		HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr, OPEN_EXISTING, 0, nullptr);
		if (file == INVALID_HANDLE_VALUE)
		{
			return settings;
		}
		std::string text;
		char buffer[16384];
		DWORD read = 0;
		while (::ReadFile(file, buffer, sizeof(buffer), &read, nullptr) && read > 0 && text.size() < (4u << 20))
		{
			text.append(buffer, read);
		}
		::CloseHandle(file);

		std::string section;
		size_t pos = 0;
		while (pos < text.size())
		{
			size_t end = text.find('\n', pos);
			if (end == std::string::npos)
			{
				end = text.size();
			}
			std::string line = text.substr(pos, end - pos);
			pos = end + 1;
			while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
			{
				line.pop_back();
			}
			if (line.empty() || line[0] == ';')
			{
				continue;
			}
			if (line[0] == '[')
			{
				section = line.substr(1, line.find(']') == std::string::npos ? std::string::npos : line.find(']') - 1);
				continue;
			}
			const size_t equals = line.find('=');
			if (equals != std::string::npos)
			{
				settings[section + "/" + line.substr(0, equals)] = line.substr(equals + 1);
			}
		}
		return settings;
	}

	// "sg.TextureQuality 3->2, sg.ShadowQuality 2->1" (key names without their [section]).
	std::string DiffSettings(const SettingsMap& before, const SettingsMap& after)
	{
		std::string out;
		int changes = 0;
		auto add = [&](const std::string& key, const std::string& from, const std::string& to)
		{
			++changes;
			if (out.size() > 120)
			{
				return;
			}
			const size_t slash = key.find('/');
			if (!out.empty())
			{
				out += ", ";
			}
			out += (slash == std::string::npos ? key : key.substr(slash + 1)) + " " + (from.empty() ? "(none)" : from) + "->" + (to.empty() ? "(none)" : to);
		};
		for (const auto& [key, value] : after)
		{
			auto it = before.find(key);
			if (it == before.end())
			{
				add(key, "", value);
			}
			else if (it->second != value)
			{
				add(key, it->second, value);
			}
		}
		for (const auto& [key, value] : before)
		{
			if (after.find(key) == after.end())
			{
				add(key, value, "");
			}
		}
		if (out.size() > 120)
		{
			out += " (" + std::to_string(changes) + " changes in all)";
		}
		return out;
	}

	const char* AbName(Collector::AbKind kind)
	{
		return kind == Collector::AbKind::Baseline ? "Baseline" : "Measure";
	}

	void StartAb(Collector::AbKind kind, int64_t now)
	{
		if (g_ab.active)
		{
			LOG_INFO("%s is still recording (%.0f s left); ignored", AbName(g_ab.kind),
				Clock::TicksToMs(g_ab.endTicks - now) / 1000.0);
			return;
		}
		if (kind == Collector::AbKind::Measure && !g_baseline.valid)
		{
			LOG_INFO("No baseline yet: recording one now. Change a setting afterwards, then press Measure.");
			kind = Collector::AbKind::Baseline;
		}
		for (ThreadEntry& entry : g_threads)
		{
			entry.abCpu100ns = 0;
		}
		g_ab = AbWindow();
		g_ab.active = true;
		g_ab.kind = kind;
		g_ab.startTicks = now;
		g_ab.endTicks = now + static_cast<int64_t>(g_settings.abSeconds) * Clock::Frequency();
		g_ab.frameMs.reserve(static_cast<size_t>(g_settings.abSeconds) * 240);
		g_ab.settings = ReadSettings();
		LOG_INFO("%s: recording %d s. Keep playing; stay in the same spot with the same view as the other run, or the "
			"difference will mostly be the scene.", AbName(kind), g_settings.abSeconds);
		WriteLine("A %lld start %s", static_cast<long long>(Clock::SinceT0Us(now)), kind == Collector::AbKind::Baseline ? "baseline" : "measure");
	}

	AbStats ComputeStats()
	{
		AbStats st;
		st.frames = g_ab.frameMs.size();
		if (st.frames == 0)
		{
			return st;
		}
		st.valid = true;
		double total = 0;
		for (float ms : g_ab.frameMs)
		{
			total += ms;
		}
		std::vector<float> sorted = g_ab.frameMs;
		std::sort(sorted.begin(), sorted.end());
		st.fps = total > 0 ? st.frames * 1000.0 / total : 0;
		st.p99 = sorted[(std::min)(sorted.size() - 1, static_cast<size_t>(0.99 * (sorted.size() - 1) + 0.5))];
		st.worst = sorted.back();
		if (g_ab.memCount > 0)
		{
			st.vramMB = g_haveVram ? g_ab.vramSum / g_ab.memCount : 0;
			st.vramMaxMB = g_ab.vramMax;
			st.wsMB = g_ab.wsSum / g_ab.memCount;
		}
		const double wallMs = Clock::TicksToMs(g_ab.endTicks - g_ab.startTicks);
		for (const ThreadEntry& entry : g_threads)
		{
			const double percent = wallMs > 0 ? entry.abCpu100ns / 10000.0 * 100.0 / wallMs : 0;
			if (entry.name == "GameThread") st.gt += percent;
			else if (StartsWith(entry.name, "RenderThread")) st.rt += percent;
			else if (StartsWith(entry.name, "RHI")) st.rhi += percent;
		}
		if (g_ab.gpuCount > 0)
		{
			st.gpu = g_ab.gpuUtilSum / g_ab.gpuCount;
			st.gpuClock = g_ab.gpuClockSum / g_ab.gpuCount;
			st.gpuTemp = g_ab.gpuTempMax;
			st.gpuPower = g_ab.gpuPowerSum / g_ab.gpuCount;
		}
		if (g_ab.stealCount > 0)
		{
			st.steal = g_ab.stealSum / g_ab.stealCount;
		}
		st.throttle = g_ab.throttleSeen;
		return st;
	}

	void WriteStatsFields(FILE* file, const AbStats& st)
	{
		std::fprintf(file, " fps=%.2f p99=%.2f worst=%.1f vram=%.0f vrammax=%.0f ws=%.0f gt=%.1f rt=%.1f rhi=%.1f gpu=%.1f clk=%.0f temp=%.0f power=%.1f steal=%.2f throttle=0x%llx",
			st.fps, st.p99, st.worst, st.vramMB, st.vramMaxMB, st.wsMB, st.gt, st.rt, st.rhi, st.gpu, st.gpuClock,
			st.gpuTemp, st.gpuPower, st.steal, st.throttle);
	}

	// ModLoader\Logs\SettingsLab-<session time>.md: one row per Baseline and Measure.
	void AppendLabRow(const char* kind, const AbStats& st, const AbStats* base, const std::string& label, int64_t now)
	{
		if (!g_labFile)
		{
			wchar_t stamp[32] = {};
			Clock::FormatT0FileStamp(stamp, 32);
			swprintf_s(g_labFileName, L"SettingsLab-%s.md", stamp);
			g_labFile = _wfsopen((LogsFolder() + L"\\" + g_labFileName).c_str(), L"wb", _SH_DENYWR);
			if (!g_labFile)
			{
				LOG_WARN("Could not create ModLoader\\Logs\\%ls; A/B results are in the logs only", g_labFileName);
				return;
			}
			char t0[40];
			Clock::FormatT0Iso(t0, sizeof(t0));
			std::fprintf(g_labFile,
				"# StarFrameTrace settings A/B results\n\n"
				"Session started %s. Times are UTC. Each Measure row shows its value, and in brackets the change "
				"from the Baseline above it. Numbers are averages over the %d s window, except Worst and VRAM max. "
				"GPU columns need the sidecar.\n\n"
				"| Time | Run | Change | fps | p99 ms | Worst ms | VRAM avg MB | VRAM max MB | Memory MB | Game thread %% | Render thread %% | RHI %% | GPU %% | GPU MHz | GPU max C | GPU W | Steal %% |\n"
				"|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|\n",
				t0, g_settings.abSeconds);
		}
		auto cell = [&](double value, double baseValue, const char* format, bool haveValue) -> std::string
		{
			if (!haveValue)
			{
				return "n/a";
			}
			char text[64];
			std::snprintf(text, sizeof(text), format, value);
			std::string out = text;
			if (base && baseValue >= 0)
			{
				char delta[48];
				std::snprintf(delta, sizeof(delta), " (%+.1f)", value - baseValue);
				out += delta;
			}
			return out;
		};
		char when[16];
		Clock::FormatUtc(now, when, sizeof(when));
		std::string change = label;
		for (char& c : change)
		{
			if (c == '|')
			{
				c = '/';
			}
		}
		const bool gpu = st.gpu >= 0;
		std::fprintf(g_labFile, "| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |\n",
			when, kind, change.empty() ? "-" : change.c_str(),
			cell(st.fps, base ? base->fps : -1, "%.1f", true).c_str(),
			cell(st.p99, base ? base->p99 : -1, "%.1f", true).c_str(),
			cell(st.worst, base ? base->worst : -1, "%.0f", true).c_str(),
			cell(st.vramMB, base ? base->vramMB : -1, "%.0f", g_haveVram).c_str(),
			cell(st.vramMaxMB, base ? base->vramMaxMB : -1, "%.0f", g_haveVram).c_str(),
			cell(st.wsMB, base ? base->wsMB : -1, "%.0f", true).c_str(),
			cell(st.gt, base ? base->gt : -1, "%.0f", true).c_str(),
			cell(st.rt, base ? base->rt : -1, "%.0f", true).c_str(),
			cell(st.rhi, base ? base->rhi : -1, "%.0f", true).c_str(),
			cell(st.gpu, base ? base->gpu : -1, "%.0f", gpu).c_str(),
			cell(st.gpuClock, base ? base->gpuClock : -1, "%.0f", gpu).c_str(),
			cell(st.gpuTemp, base ? base->gpuTemp : -1, "%.0f", gpu).c_str(),
			cell(st.gpuPower, base ? base->gpuPower : -1, "%.0f", gpu).c_str(),
			cell(st.steal, base ? base->steal : -1, "%.1f", st.steal >= 0).c_str());
		std::fflush(g_labFile);
	}

	void FinishAb(int64_t now)
	{
		const AbStats st = ComputeStats();
		const Collector::AbKind kind = g_ab.kind;
		g_ab.active = false;
		if (!st.valid)
		{
			LOG_WARN("%s recorded no frames (was the game paused?): not used", AbName(kind));
			return;
		}
		char throttle[96];
		DescribeThrottle(st.throttle, throttle, sizeof(throttle));
		char gpuText[160] = {};
		if (st.gpu >= 0)
		{
			std::snprintf(gpuText, sizeof(gpuText), ", GPU %.0f%% at %.0f MHz, %.0f W, max %.0f C%s%s", st.gpu, st.gpuClock,
				st.gpuPower, st.gpuTemp, throttle[0] ? ", throttled: " : "", throttle);
		}

		if (kind == Collector::AbKind::Baseline)
		{
			g_baseline = st;
			g_baselineSettings = g_ab.settings;
			LOG_INFO("Baseline: %.1f fps, p99 %.1f ms, worst %.0f ms, VRAM %.0f MB avg (max %.0f), game thread %.0f%%, render thread %.0f%%, RHI %.0f%%%s. Now change a setting, then press Measure.",
				st.fps, st.p99, st.worst, st.vramMB, st.vramMaxMB, st.gt, st.rt, st.rhi, gpuText);
			if (g_file)
			{
				std::fprintf(g_file, "A %lld baseline", static_cast<long long>(Clock::SinceT0Us(now)));
				WriteStatsFields(g_file, st);
				std::fputc('\n', g_file);
			}
			AppendLabRow("Baseline", st, nullptr, "", now);
			return;
		}

		std::string label;
		{
			std::lock_guard<std::mutex> lock(g_labelMutex);
			label.swap(g_pendingLabel);
		}
		const std::string diff = DiffSettings(g_baselineSettings, g_ab.settings);
		if (label.empty())
		{
			label = diff.empty() ? "no change in the settings file" : diff;
		}
		else if (!diff.empty())
		{
			label += " (" + diff + ")";
		}
		++g_measureCount;
		const AbStats& b = g_baseline;
		LOG_INFO("Measure %d [%s]: fps %.1f -> %.1f (%+.1f), p99 %.1f -> %.1f ms, VRAM %.0f -> %.0f MB (%+.0f), game thread %.0f -> %.0f%%, render thread %.0f -> %.0f%%%s",
			g_measureCount, label.c_str(), b.fps, st.fps, st.fps - b.fps, b.p99, st.p99, b.vramMB, st.vramMB, st.vramMB - b.vramMB,
			b.gt, st.gt, b.rt, st.rt, gpuText);
		if (g_file)
		{
			std::fprintf(g_file, "A %lld measure", static_cast<long long>(Clock::SinceT0Us(now)));
			WriteStatsFields(g_file, st);
			std::fprintf(g_file, " label=%s\n", label.c_str());
		}
		AppendLabRow("Measure", st, &b, label, now);

		Collector::AbResultView view = {};
		strncpy_s(view.label, label.c_str(), _TRUNCATE);
		view.fpsBase = b.fps;
		view.fpsNew = st.fps;
		view.p99Base = b.p99;
		view.p99New = st.p99;
		view.vramBaseMB = b.vramMB;
		view.vramNewMB = st.vramMB;
		view.gtBase = b.gt;
		view.gtNew = st.gt;
		view.rtBase = b.rt;
		view.rtNew = st.rt;
		view.gpuBase = b.gpu;
		view.gpuNew = st.gpu;
		g_abResults.insert(g_abResults.begin(), view);
		if (g_abResults.size() > 5)
		{
			g_abResults.pop_back();
		}
	}

	void ProcessAb(int64_t now)
	{
		const int request = g_abRequest.exchange(0);
		if (request != 0)
		{
			StartAb(request == 1 ? Collector::AbKind::Baseline : Collector::AbKind::Measure, now);
		}
		if (g_ab.active && now >= g_ab.endTicks)
		{
			FinishAb(now);
		}
	}

	void UpdateOverlay(int64_t now)
	{
		Collector::OverlayData data;
		data.recording = true;
		{
			std::lock_guard<std::mutex> lock(g_statusMutex);
			data.fps1s = g_status.lastSecondFps;
		}
		if (!g_recent.empty())
		{
			std::vector<float> sorted;
			sorted.reserve(g_recent.size());
			for (const auto& entry : g_recent)
			{
				sorted.push_back(entry.second);
			}
			std::sort(sorted.begin(), sorted.end());
			data.p99Ms5s = sorted[(std::min)(sorted.size() - 1, static_cast<size_t>(0.99 * (sorted.size() - 1) + 0.5))];
			data.worstMs5s = sorted.back();
		}
		data.haveVram = g_haveVram;
		data.vramMB = static_cast<double>(g_vramMB);
		data.budgetMB = static_cast<double>(g_budgetMB);
		data.wsMB = static_cast<double>(g_wsMB);
		data.gtPct = g_live.gt;
		data.rtPct = g_live.rt;
		data.rhiPct = g_live.rhi;
		data.otherPct = g_live.other;
		strncpy_s(data.otherName, g_live.otherName.c_str(), _TRUNCATE);
		data.gpuFresh = g_gpu.fresh;
		data.gpuUtil = g_gpu.util;
		data.gpuClockMHz = g_gpu.clockMHz;
		data.gpuTempC = g_gpu.tempC;
		data.gpuPowerW = g_gpu.powerW;
		data.gpuVramUsedMB = g_gpu.vramUsedMB;
		data.gpuThrottle = g_gpu.throttle;
		data.stealPct = g_gpu.fresh ? g_gpu.steal : -1;
		data.iowaitPct = g_gpu.fresh ? g_gpu.iowait : -1;
		GuessLimit(data.fps1s, data.limit, sizeof(data.limit));
		data.abPhase = g_ab.active ? (g_ab.kind == Collector::AbKind::Baseline ? 1 : 2) : 0;
		data.abRemaining = g_ab.active ? (std::max)(0.0, Clock::TicksToMs(g_ab.endTicks - now) / 1000.0) : 0;
		data.haveBaseline = g_baseline.valid;
		data.baselineVramMB = g_baseline.vramMB;
		data.resultCount = static_cast<int>(g_abResults.size());
		for (size_t i = 0; i < g_abResults.size(); ++i)
		{
			data.results[i] = g_abResults[i];
		}
		std::lock_guard<std::mutex> lock(g_overlayMutex);
		g_overlay = data;
	}

	// ---------------------------------------------------------------- frames, summaries, drops

	void EndDrop(int64_t now)
	{
		char when[16], threads[256], memory[96];
		Clock::FormatUtc(g_drop.startTicks, when, sizeof(when));
		const double seconds = Clock::TicksToMs(now - g_drop.startTicks) / 1000.0;
		const double avgFps = g_drop.totalMs > 0 ? g_drop.frames * 1000.0 / g_drop.totalMs : 0;
		const double gtPercent = g_drop.totalMs > 0 ? g_drop.gameThreadCpuMs * 100.0 / g_drop.totalMs : 0;
		BusiestThreads(true, g_drop.totalMs, threads, sizeof(threads));
		MemoryText(memory, sizeof(memory));
		char vramChange[64] = {};
		if (g_settings.trackMemory && g_haveVram)
		{
			std::snprintf(vramChange, sizeof(vramChange), " (VRAM %.1f GB at start)", g_drop.startVramMB / 1024.0);
		}
		LOG_INFO("Drop #%d ended: %.1f s at %.1f fps avg from %s UTC, worst frame %.0f ms | game thread CPU %.0f%% | busiest: %s%s%s%s",
			g_dropCount, seconds, avgFps, when, g_drop.worstMs, gtPercent, threads, memory, vramChange,
			g_drop.markers ? " | marked" : "");
		WriteLine("D %lld end seconds=%.2f fps=%.1f worst_ms=%.0f gt_cpu=%.0f", static_cast<long long>(Clock::SinceT0Us(now)),
			seconds, avgFps, g_drop.worstMs, gtPercent);
		g_drop = Drop();
		for (ThreadEntry& entry : g_threads)
		{
			entry.dropCpu100ns = 0;
		}
	}

	void UpdateDrop(const FrameRecord& frame, float ms, double gtMs)
	{
		// The last second of frames, rolling.
		g_window.push_back({ frame.endTicks, frame.durationTicks, gtMs });
		g_windowTicks += frame.durationTicks;
		const int64_t second = Clock::Frequency();
		while (g_window.size() > 1 && g_windowTicks - g_window.front().durationTicks >= second)
		{
			g_windowTicks -= g_window.front().durationTicks;
			g_window.pop_front();
		}
		if (g_windowTicks < second / 2)
		{
			return; // under half a second of history yet
		}
		const double fps = static_cast<double>(g_window.size()) * static_cast<double>(second) / static_cast<double>(g_windowTicks);
		{
			std::lock_guard<std::mutex> lock(g_statusMutex);
			g_status.lastSecondFps = fps;
		}

		if (!g_drop.active && fps < g_settings.dropFps)
		{
			g_drop.active = true;
			g_drop.startTicks = frame.endTicks - g_windowTicks;
			g_drop.startVramMB = g_vramMB;
			g_drop.startWsMB = g_wsMB;
			++g_dropCount;
			char when[16];
			Clock::FormatUtc(g_drop.startTicks, when, sizeof(when));
			LOG_INFO("Drop #%d started around %s UTC: the last second averaged %.1f fps", g_dropCount, when, fps);
			WriteLine("D %lld start fps=%.1f", static_cast<long long>(Clock::SinceT0Us(frame.endTicks)), fps);
			// The frames of that second count towards the drop.
			for (const WindowFrame& entry : g_window)
			{
				const float entryMs = static_cast<float>(Clock::TicksToMs(entry.durationTicks));
				g_drop.frames += 1;
				g_drop.totalMs += entryMs;
				g_drop.gameThreadCpuMs += entry.gameThreadMs;
				g_drop.worstMs = (std::max)(g_drop.worstMs, entryMs);
			}
			g_aboveSinceTicks = 0;
			return;
		}
		if (g_drop.active)
		{
			g_drop.frames += 1;
			g_drop.totalMs += ms;
			g_drop.gameThreadCpuMs += gtMs;
			g_drop.worstMs = (std::max)(g_drop.worstMs, ms);
			// Over at 5 fps above the threshold, held for a second (no flapping at the edge).
			if (fps >= g_settings.dropFps + 5)
			{
				if (g_aboveSinceTicks == 0)
				{
					g_aboveSinceTicks = frame.endTicks;
				}
				else if (frame.endTicks - g_aboveSinceTicks >= second)
				{
					EndDrop(frame.endTicks);
				}
			}
			else
			{
				g_aboveSinceTicks = 0;
			}
		}
	}

	void WriteSummary(int64_t now)
	{
		Period& p = g_period;
		if (p.frameMs.empty())
		{
			p.startTicks = now;
			return;
		}
		std::vector<float> sorted = p.frameMs;
		std::sort(sorted.begin(), sorted.end());
		auto percentile = [&](double fraction)
		{
			const size_t index = (std::min)(sorted.size() - 1, static_cast<size_t>(fraction * static_cast<double>(sorted.size() - 1) + 0.5));
			return sorted[index];
		};
		const double avgFps = p.totalMs > 0 ? p.frameMs.size() * 1000.0 / p.totalMs : 0;
		const double wallMs = Clock::TicksToMs(now - p.startTicks);
		char threads[256] = {}, memory[96] = {}, sampler[96] = {};
		if (g_settings.trackThreads)
		{
			BusiestThreads(false, wallMs, threads, sizeof(threads));
		}
		MemoryText(memory, sizeof(memory));
		if (g_gameThread && g_samplesTaken > 0)
		{
			std::snprintf(sampler, sizeof(sampler), " | sampler pause avg %.0f us", Clock::TicksToMs(g_pauseTicksTotal) * 1000.0 / g_samplesTaken);
		}
		LOG_INFO("%.0f s: %.1f fps avg, frame times p99 %.1f ms / worst %.0f ms, %d slow (>=%d ms) | game thread CPU %.0f%%%s%s%s%s",
			wallMs / 1000.0, avgFps, percentile(0.99), p.worstMs, p.slow, g_settings.slowFrameMs,
			p.totalMs > 0 ? p.gameThreadCpuMs * 100.0 / p.totalMs : 0.0,
			threads[0] ? " | busiest: " : "", threads, memory, sampler);

		for (ThreadEntry& entry : g_threads)
		{
			entry.periodCpu100ns = 0;
		}
		g_period = Period();
		g_period.startTicks = now;
		g_period.frameMs.reserve(4096);
	}

	void HandleFrame(const FrameRecord& frame)
	{
		const float ms = static_cast<float>(Clock::TicksToMs(frame.durationTicks));
		const double gtMs = static_cast<double>(frame.gameThreadCpu100ns) / 10000.0;
		WriteLine("F %llu %lld %lld %llu", static_cast<unsigned long long>(frame.index),
			static_cast<long long>(Clock::SinceT0Us(frame.endTicks)), static_cast<long long>(Clock::TicksToUs(frame.durationTicks)),
			static_cast<unsigned long long>(frame.gameThreadCpu100ns / 10));

		++g_totalFrames;
		g_totalMs += ms;
		g_lastFrameIndex = frame.index;
		g_period.frameMs.push_back(ms);
		g_period.totalMs += ms;
		g_period.gameThreadCpuMs += gtMs;
		g_period.worstMs = (std::max)(g_period.worstMs, ms);
		AbOnFrame(frame.endTicks, ms);

		if (ms >= g_settings.slowFrameMs)
		{
			++g_period.slow;
			++g_totalSlow;
			if (g_gameThread)
			{
				WriteSlowFrameSamples(frame);
			}
			if (g_period.slowLogged < g_settings.slowFrameLogLimit)
			{
				++g_period.slowLogged;
				char when[16];
				Clock::FormatUtc(frame.endTicks, when, sizeof(when));
				LOG_INFO("Slow frame %llu: %.0f ms at %s UTC, game thread CPU %.0f ms (%s)",
					static_cast<unsigned long long>(frame.index), ms, when, gtMs,
					gtMs >= ms * 0.7 ? "game thread busy" : "game thread mostly waiting: render thread, GPU or I/O");
			}
		}
		UpdateDrop(frame, ms, gtMs);
	}

	// ---------------------------------------------------------------- markers and status

	void FlushMarkers()
	{
		std::vector<PendingMarker> markers;
		{
			std::lock_guard<std::mutex> lock(g_markerMutex);
			markers.swap(g_pendingMarkers);
		}
		for (const PendingMarker& marker : markers)
		{
			++g_markerCount;
			if (g_drop.active)
			{
				++g_drop.markers;
			}
			char when[16];
			Clock::FormatUtc(marker.ticks, when, sizeof(when));
			LOG_INFO("Marker %d (%s) at %s UTC%s%s", g_markerCount, marker.source.c_str(), when,
				marker.text.empty() ? "" : ": ", marker.text.c_str());
			WriteLine("K %lld %s %s", static_cast<long long>(Clock::SinceT0Us(marker.ticks)), marker.source.c_str(), marker.text.c_str());
		}
	}

	void UpdateStatus()
	{
		std::lock_guard<std::mutex> lock(g_statusMutex);
		g_status.inDrop = g_drop.active;
		g_status.drops = g_dropCount;
		g_status.slowFrames = g_totalSlow;
		g_status.samples = g_samplesTaken;
		g_status.avgPauseUs = g_samplesTaken ? Clock::TicksToMs(g_pauseTicksTotal) * 1000.0 / g_samplesTaken : 0;
		g_status.maxPauseUs = Clock::TicksToMs(g_pauseTicksMax) * 1000.0;
		g_status.vramMB = g_vramMB;
		g_status.budgetMB = g_budgetMB;
		g_status.wsMB = g_wsMB;
		g_status.framesLost = g_framesLost.load();
	}

	// ---------------------------------------------------------------- the collector thread

	void WriteSessionSummary(int64_t now)
	{
		if (g_drop.active)
		{
			EndDrop(now);
		}
		WriteSummary(now);
		const double avgFps = g_totalMs > 0 ? g_totalFrames * 1000.0 / g_totalMs : 0;
		LOG_INFO("Session: %llu frames, %.1f fps avg, %llu slow frames, %d drop(s), %d marker(s), %llu samples "
			"(pause avg %.0f us, max %.0f us), %llu frame records lost%s%s; data in ModLoader\\Logs\\%ls",
			static_cast<unsigned long long>(g_totalFrames), avgFps, static_cast<unsigned long long>(g_totalSlow), g_dropCount,
			g_markerCount, static_cast<unsigned long long>(g_samplesTaken),
			g_samplesTaken ? Clock::TicksToMs(g_pauseTicksTotal) * 1000.0 / g_samplesTaken : 0.0,
			Clock::TicksToMs(g_pauseTicksMax) * 1000.0, static_cast<unsigned long long>(g_framesLost.load()),
			g_peakVramMB ? ", VRAM peak " : "", g_peakVramMB ? (std::to_string(g_peakVramMB) + " MB").c_str() : "", g_fileName);
		if (g_measureCount > 0 || g_baseline.valid)
		{
			LOG_INFO("Settings A/B: %d measure(s); table in ModLoader\\Logs\\%ls", g_measureCount, g_labFileName);
		}
	}

	DWORD WINAPI CollectorMain(LPVOID)
	{
		using SetThreadDescription_t = HRESULT(WINAPI*)(HANDLE, PCWSTR);
		HMODULE kernelBase = ::GetModuleHandleW(L"kernelbase.dll");
		if (auto setName = kernelBase ? reinterpret_cast<SetThreadDescription_t>(::GetProcAddress(kernelBase, "SetThreadDescription")) : nullptr)
		{
			setName(::GetCurrentThread(), L"StarFrameTrace");
		}
		::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

		// 1 ms sleeps on Windows need the finer timer; under Wine they are already fine.
		using TimePeriod_t = UINT(WINAPI*)(UINT);
		HMODULE winmm = ::LoadLibraryW(L"winmm.dll");
		const auto timeBegin = winmm ? reinterpret_cast<TimePeriod_t>(::GetProcAddress(winmm, "timeBeginPeriod")) : nullptr;
		const auto timeEnd = winmm ? reinterpret_cast<TimePeriod_t>(::GetProcAddress(winmm, "timeEndPeriod")) : nullptr;
		if (timeBegin)
		{
			timeBegin(1);
		}

		// Wait for the first engine tick, which tells us which thread is the game thread.
		while (!g_stopRequested.load() && g_gameThreadId.load() == 0)
		{
			::Sleep(10);
		}
		if (!g_stopRequested.load())
		{
			const DWORD gameThread = g_gameThreadId.load();
			LOG_INFO("Game thread is %lu; recording", static_cast<unsigned long>(gameThread));
			if (g_settings.sampleGameThread && OpenGameThread(gameThread))
			{
				LOG_INFO("Sampler on: %d samples/s, up to %d frames deep", g_settings.sampleRateHz, g_settings.stackDepth);
			}
		}

		const int64_t frequency = Clock::Frequency();
		const int64_t samplePeriod = g_settings.sampleRateHz > 0 ? frequency / g_settings.sampleRateHz : frequency;
		int64_t now = Clock::Now();
		int64_t nextSample = now;
		int64_t nextSweep = now;
		int64_t nextThreadList = now;
		int64_t nextMemory = now;
		int64_t nextFlush = now + frequency;
		int64_t nextModuleList = now + 5 * frequency;
		int64_t nextSummary = g_settings.summarySeconds > 0 ? now + g_settings.summarySeconds * frequency : INT64_MAX;
		int64_t nextLive = now + frequency;
		int64_t nextOverlay = now;
		g_live.lastTicks = now;
		g_period.startTicks = now;

		while (!g_stopRequested.load())
		{
			now = Clock::Now();

			if (g_gameThread && now >= nextSample)
			{
				TakeSample(now);
				nextSample += samplePeriod;
				if (nextSample < now)
				{
					nextSample = now + samplePeriod; // fell behind: skip, don't burst
				}
			}

			FrameRecord frame;
			while (g_frames.Pop(frame))
			{
				HandleFrame(frame);
			}

			if (g_settings.trackThreads)
			{
				if (now >= nextThreadList)
				{
					RefreshThreadList();
					nextThreadList = now + 2 * frequency;
				}
				if (now >= nextSweep)
				{
					SweepThreads(now);
					nextSweep = now + frequency / 10;
				}
			}
			if (g_settings.trackMemory && now >= nextMemory)
			{
				SampleMemory(now);
				nextMemory = now + frequency;
			}
			if (now >= nextModuleList)
			{
				RefreshModules();
				nextModuleList = now + 5 * frequency;
			}
			FlushMarkers();
			ProcessAb(now);
			if (now >= nextLive)
			{
				UpdateLive(now);
				nextLive = now + frequency;
			}
			if (now >= nextOverlay)
			{
				UpdateOverlay(now);
				nextOverlay = now + frequency / 4;
			}
			if (now >= nextSummary)
			{
				WriteSummary(now);
				nextSummary = now + g_settings.summarySeconds * frequency;
			}
			if (now >= nextFlush)
			{
				UpdateStatus();
				if (g_file)
				{
					std::fflush(g_file);
				}
				nextFlush = now + frequency;
			}

			// Sleep until the next sample is due (at least 1 ms).
			const int64_t untilSample = g_gameThread ? nextSample - Clock::Now() : frequency / 100;
			DWORD sleepMs = 0;
			if (untilSample > 0)
			{
				const int64_t ms = untilSample * 1000 / frequency;
				sleepMs = ms < 1 ? 1 : (ms > 10 ? 10 : static_cast<DWORD>(ms));
			}
			::Sleep(sleepMs);
		}

		FrameRecord frame;
		while (g_frames.Pop(frame))
		{
			HandleFrame(frame);
		}
		FlushMarkers();
		WriteSessionSummary(Clock::Now());
		if (g_file)
		{
			std::fflush(g_file);
		}
		if (timeEnd)
		{
			timeEnd(1);
		}
		return 0;
	}
}

namespace Collector
{
	bool Start(const Settings& settings, const char* pluginVersion)
	{
		if (g_running.load())
		{
			return true;
		}
		g_settings = settings;
		g_settings.stackDepth = (std::max)(1, (std::min)(g_settings.stackDepth, kMaxDepth));
		g_settings.sampleRateHz = (std::max)(1, (std::min)(g_settings.sampleRateHz, 2000));
		g_settings.abSeconds = (std::max)(3, (std::min)(g_settings.abSeconds, 300));
		g_version = pluginVersion ? pluginVersion : "dev";

		FILETIME utc = {};
		::GetSystemTimePreciseAsFileTime(&utc);
		Clock::SetT0(Clock::Now(), utc);

		const std::wstring folder = LogsFolder();
		::CreateDirectoryW(folder.c_str(), nullptr);
		PruneOldSessions(folder, g_settings.keepSessions);

		wchar_t stamp[32] = {};
		Clock::FormatT0FileStamp(stamp, 32);
		swprintf_s(g_fileName, L"FrameTrace-%s.txt", stamp);
		// Others may read it while the game runs (to copy or look at it); nobody else writes.
		g_file = _wfsopen((folder + L"\\" + g_fileName).c_str(), L"wb", _SH_DENYWR);
		if (!g_file)
		{
			LOG_ERROR("Could not create ModLoader\\Logs\\%ls (error %d); not recording", g_fileName, errno);
			return false;
		}
		std::setvbuf(g_file, nullptr, _IOFBF, 256 * 1024);

		HMODULE kernelBase = ::GetModuleHandleW(L"kernelbase.dll");
		g_getThreadDescription = kernelBase
			? reinterpret_cast<GetThreadDescription_t>(::GetProcAddress(kernelBase, "GetThreadDescription"))
			: nullptr;

		wchar_t exe[MAX_PATH * 2] = {};
		::GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
		const wchar_t* exeName = std::wcsrchr(exe, L'\\') ? std::wcsrchr(exe, L'\\') + 1 : exe;
		char exeUtf8[MAX_PATH] = {};
		::WideCharToMultiByte(CP_UTF8, 0, exeName, -1, exeUtf8, sizeof(exeUtf8) - 1, nullptr, nullptr);
		char t0[40] = {};
		Clock::FormatT0Iso(t0, sizeof(t0));

		std::fprintf(g_file, "# StarFrameTrace session file. Turn it into a report with tools/frametrace_report.py.\n");
		WriteLine("H format=1 plugin=%s t0_utc=%s qpc_hz=%lld sample_hz=%d depth=%d slow_ms=%d drop_fps=%d baseline_every=%d exe=%s",
			g_version.c_str(), t0, static_cast<long long>(Clock::Frequency()),
			g_settings.sampleGameThread ? g_settings.sampleRateHz : 0, g_settings.stackDepth, g_settings.slowFrameMs,
			g_settings.dropFps, g_settings.baselineEvery, exeUtf8);

		RefreshModules();
		if (g_settings.trackMemory)
		{
			GpuMemory::Initialize();
		}
		g_period.frameMs.reserve(4096);

		g_stopRequested.store(false);
		g_thread = ::CreateThread(nullptr, 0, &CollectorMain, nullptr, 0, nullptr);
		if (!g_thread)
		{
			LOG_ERROR("Could not start the collector thread (error %lu)", ::GetLastError());
			std::fclose(g_file);
			g_file = nullptr;
			return false;
		}
		g_running.store(true);
		LOG_INFO("Recording to ModLoader\\Logs\\%ls (slow frame >= %d ms, drop under %d fps, summary every %d s)",
			g_fileName, g_settings.slowFrameMs, g_settings.dropFps, g_settings.summarySeconds);
		return true;
	}

	void Stop()
	{
		if (!g_running.exchange(false))
		{
			return;
		}
		g_stopRequested.store(true);
		if (g_thread)
		{
			if (::WaitForSingleObject(g_thread, 5000) != WAIT_OBJECT_0)
			{
				LOG_WARN("The collector thread did not stop within 5 s");
			}
			::CloseHandle(g_thread);
			g_thread = nullptr;
		}
		if (g_file)
		{
			std::fclose(g_file);
			g_file = nullptr;
		}
		if (g_labFile)
		{
			std::fclose(g_labFile);
			g_labFile = nullptr;
		}
		{
			std::lock_guard<std::mutex> lock(g_overlayMutex);
			g_overlay.recording = false;
		}
		if (g_gameThread)
		{
			::CloseHandle(g_gameThread);
			g_gameThread = nullptr;
		}
		for (ThreadEntry& entry : g_threads)
		{
			::CloseHandle(entry.handle);
		}
		g_threads.clear();
		GpuMemory::Shutdown();
	}

	void OnGameTick()
	{
		static int64_t lastTicks = 0;
		static uint64_t lastCpu = 0;
		static uint64_t index = 0;
		if (!g_running.load(std::memory_order_relaxed))
		{
			lastTicks = 0;
			return;
		}
		const int64_t now = Clock::Now();
		const uint64_t cpu = ThreadCpu100ns(::GetCurrentThread());
		if (lastTicks == 0)
		{
			g_gameThreadId.store(::GetCurrentThreadId());
		}
		else
		{
			FrameRecord record;
			record.index = ++index;
			record.endTicks = now;
			record.durationTicks = now - lastTicks;
			record.gameThreadCpu100ns = cpu >= lastCpu ? cpu - lastCpu : 0;
			if (!g_frames.Push(record))
			{
				g_framesLost.fetch_add(1, std::memory_order_relaxed);
			}
		}
		lastTicks = now;
		lastCpu = cpu;
	}

	void RequestAb(AbKind kind)
	{
		g_abRequest.store(kind == AbKind::Baseline ? 1 : 2);
	}

	void SetAbLabel(const char* text)
	{
		std::lock_guard<std::mutex> lock(g_labelMutex);
		g_pendingLabel = text ? text : "";
		for (char& c : g_pendingLabel)
		{
			if (c == '\n' || c == '\r')
			{
				c = ' ';
			}
		}
	}

	void GetOverlayData(OverlayData& out)
	{
		std::lock_guard<std::mutex> lock(g_overlayMutex);
		out = g_overlay;
	}

	void AddMarker(const char* source, const char* text)
	{
		PendingMarker marker;
		marker.ticks = Clock::Now();
		marker.source = source ? source : "?";
		marker.text = text ? text : "";
		for (char& c : marker.text)
		{
			if (c == '\n' || c == '\r')
			{
				c = ' ';
			}
		}
		std::lock_guard<std::mutex> lock(g_markerMutex);
		g_pendingMarkers.push_back(std::move(marker));
	}

	void DescribeStatus(void (*line)(const char* text, void* context), void* context)
	{
		if (!g_running.load())
		{
			line("Not recording (see the mod loader log for why)", context);
			return;
		}
		Status status;
		{
			std::lock_guard<std::mutex> lock(g_statusMutex);
			status = g_status;
		}
		char text[256];
		std::snprintf(text, sizeof(text), "Recording to ModLoader\\Logs\\%ls", g_fileName);
		// %ls in snprintf is fine with MSVC; keep the name ASCII-safe anyway.
		line(text, context);
		std::snprintf(text, sizeof(text), "Last second: %.1f fps%s | drops so far: %d | slow frames: %llu",
			status.lastSecondFps, status.inDrop ? " (IN A DROP)" : "", status.drops,
			static_cast<unsigned long long>(status.slowFrames));
		line(text, context);
		std::snprintf(text, sizeof(text), "Sampler: %llu samples, pause avg %.0f us, max %.0f us | frame records lost: %llu",
			static_cast<unsigned long long>(status.samples), status.avgPauseUs, status.maxPauseUs,
			static_cast<unsigned long long>(status.framesLost));
		line(text, context);
		if (status.budgetMB)
		{
			std::snprintf(text, sizeof(text), "Memory %.1f GB | VRAM %.1f / %.1f GB", status.wsMB / 1024.0,
				status.vramMB / 1024.0, status.budgetMB / 1024.0);
		}
		else
		{
			std::snprintf(text, sizeof(text), "Memory %.1f GB | VRAM: no data", status.wsMB / 1024.0);
		}
		line(text, context);
	}
}
