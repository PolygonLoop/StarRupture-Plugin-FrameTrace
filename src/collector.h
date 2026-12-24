#pragma once

#include <cstddef>
#include <cstdint>

// Everything StarFrameTrace records. One background thread (the collector) does all the work;
// the game thread only stamps the time once per frame (OnGameTick).
namespace Collector
{
	struct Settings
	{
		int  slowFrameMs = 40;        // a frame at least this long is "slow" (40 ms = under 25 fps)
		int  dropFps = 35;            // a drop starts when the last second averages under this
		int  summarySeconds = 10;     // a summary line this often (0 = off)
		int  slowFrameLogLimit = 5;   // slow-frame lines per summary period in the log (all go to the file)
		bool sampleGameThread = true; // record where the game thread is, for the report
		int  sampleRateHz = 250;
		int  stackDepth = 32;
		int  baselineEvery = 25;      // also keep every Nth sample outside slow frames (0 = none)
		bool trackThreads = true;     // CPU time per named thread
		bool trackMemory = true;      // process memory and VRAM
		int  keepSessions = 10;       // session files kept in ModLoader\Logs (0 = keep all)
		int  abSeconds = 15;          // length of a Baseline or Measure window
	};

	// ---- Settings A/B: Baseline, then Measure after changing something ----

	enum class AbKind { Baseline, Measure };

	// Starts a Baseline or Measure window of Settings::abSeconds (from a key, the overlay or the
	// console). Safe from any thread; the collector picks it up within a few milliseconds.
	void RequestAb(AbKind kind);

	// A label for the next Measure result, in place of (or next to) the settings-file diff.
	void SetAbLabel(const char* text);

	// ---- Live numbers for the overlay ----

	struct AbResultView
	{
		char label[160];
		double fpsBase, fpsNew;
		double p99Base, p99New;
		double vramBaseMB, vramNewMB;
		double gtBase, gtNew, rtBase, rtNew;
		double gpuBase, gpuNew;   // -1 = no sidecar data
	};

	struct OverlayData
	{
		bool   recording = false;
		double fps1s = 0, p99Ms5s = 0, worstMs5s = 0;
		bool   haveVram = false;
		double vramMB = 0, budgetMB = 0, wsMB = 0;
		double gtPct = 0, rtPct = 0, rhiPct = 0, otherPct = 0;
		char   otherName[48] = {};
		bool   gpuFresh = false;         // sidecar data less than 3 s old
		double gpuUtil = 0, gpuClockMHz = 0, gpuTempC = 0, gpuPowerW = 0, gpuVramUsedMB = 0;
		unsigned long long gpuThrottle = 0;
		double stealPct = -1, iowaitPct = -1;
		char   limit[96] = {};           // best guess at what limits the frame rate now
		int    abPhase = 0;              // 0 idle, 1 baseline running, 2 measure running
		double abRemaining = 0;
		bool   haveBaseline = false;
		double baselineVramMB = 0;
		int    resultCount = 0;
		AbResultView results[5];         // newest first
	};

	void GetOverlayData(OverlayData& out);

	// Opens the session file and starts the collector thread. False if the file can't be made.
	bool Start(const Settings& settings, const char* pluginVersion);

	// Writes the session summary, flushes, and stops the thread. Safe to call twice.
	void Stop();

	// Called by the engine tick on the game thread, once per frame. Cheap: two clock reads and a
	// queue push.
	void OnGameTick();

	// A marker in the log and the session file: from the key bind or the console command.
	void AddMarker(const char* source, const char* text);

	// One line of current status per call to `line` (for the console command).
	void DescribeStatus(void (*line)(const char* text, void* context), void* context);
}
