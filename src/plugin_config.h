#pragma once

#include "plugin_interface.h"

// Settings, in Binaries\Win64\ModLoader\Plugins\config\StarFrameTrace.ini and on the mod loader's
// config page. All but MarkerKey apply at the next game start. [General] Enabled belongs to the
// mod loader, so it is not declared here.
namespace PluginConfig
{
	inline constexpr const char* Section = "Settings";

	inline constexpr const char* KeySlowFrameMs = "SlowFrameMs";
	inline constexpr const char* KeyDropFps = "DropFps";
	inline constexpr const char* KeySummarySeconds = "SummarySeconds";
	inline constexpr const char* KeySlowFrameLogLimit = "SlowFrameLogLimit";
	inline constexpr const char* KeySampleGameThread = "SampleGameThread";
	inline constexpr const char* KeySampleRateHz = "SampleRateHz";
	inline constexpr const char* KeyStackDepth = "StackDepth";
	inline constexpr const char* KeyBaselineEvery = "BaselineEvery";
	inline constexpr const char* KeyTrackThreads = "TrackThreads";
	inline constexpr const char* KeyTrackMemory = "TrackMemory";
	inline constexpr const char* KeyKeepSessions = "KeepSessions";
	inline constexpr const char* KeyMarkerKey = "MarkerKey";
	inline constexpr const char* KeyOverlayKey = "OverlayKey";
	inline constexpr const char* KeyBaselineKey = "BaselineKey";
	inline constexpr const char* KeyMeasureKey = "MeasureKey";
	inline constexpr const char* KeyAbSeconds = "ABSeconds";

	inline constexpr const char* DefaultMarkerKey = "Ctrl+F9";
	inline constexpr const char* DefaultOverlayKey = "Ctrl+F10";
	inline constexpr const char* DefaultBaselineKey = "Ctrl+F11";
	inline constexpr const char* DefaultMeasureKey = "Ctrl+F12";

	static const ConfigEntry CONFIG_ENTRIES[] = {
		{ Section, KeySlowFrameMs, ConfigValueType::Integer, "40",
			"A frame at least this long counts as slow: logged (up to SlowFrameLogLimit per summary) and, with "
			"SampleGameThread on, its stack samples saved for the report. 40 ms = under 25 fps. Restart to apply.",
			17.0f, 1000.0f },
		{ Section, KeyDropFps, ConfigValueType::Integer, "35",
			"A drop starts when the last second averages under this many fps, and ends once it is 5 fps above "
			"for a second. Each drop gets a start and an end line with what was busy. Restart to apply.",
			5.0f, 240.0f },
		{ Section, KeySummarySeconds, ConfigValueType::Integer, "10",
			"A summary line (fps, frame times, busiest threads, memory, VRAM) this often. 0 = off. Restart to apply.",
			0.0f, 600.0f },
		{ Section, KeySlowFrameLogLimit, ConfigValueType::Integer, "5",
			"Slow-frame lines in the log per summary period; the session file has every frame anyway. Restart to apply.",
			0.0f, 1000.0f },
		{ Section, KeySampleGameThread, ConfigValueType::Boolean, "true",
			"Record where the game thread is in its code, a few hundred times a second, so the report can say "
			"which functions the time went to during slow frames. Pauses the game thread for some microseconds "
			"per sample (the log reports the average). Restart to apply.",
			0.0f, 0.0f },
		{ Section, KeySampleRateHz, ConfigValueType::Integer, "250",
			"Samples per second while SampleGameThread is on. Higher catches shorter spikes and costs more. Restart to apply.",
			20.0f, 1000.0f },
		{ Section, KeyStackDepth, ConfigValueType::Integer, "32",
			"Call-stack depth kept per sample. Restart to apply.",
			4.0f, 64.0f },
		{ Section, KeyBaselineEvery, ConfigValueType::Integer, "25",
			"Also keep every Nth sample outside slow frames, so the report can compare drops with normal play. "
			"0 = slow frames only. Restart to apply.",
			0.0f, 10000.0f },
		{ Section, KeyTrackThreads, ConfigValueType::Boolean, "true",
			"CPU time of every game thread by name (GameThread, RenderThread, RHI, workers, audio), every 100 ms. Restart to apply.",
			0.0f, 0.0f },
		{ Section, KeyTrackMemory, ConfigValueType::Boolean, "true",
			"Process memory, page faults and VRAM use against its budget, every second. Restart to apply.",
			0.0f, 0.0f },
		{ Section, KeyKeepSessions, ConfigValueType::Integer, "10",
			"Session files (FrameTrace-*.txt in ModLoader\\Logs) to keep; older ones are deleted at startup. "
			"A session file is roughly 10-30 MB per hour. 0 = keep all.",
			0.0f, 1000.0f },
		{ Section, KeyMarkerKey, ConfigValueType::Keybind, DefaultMarkerKey,
			"Press when the game stutters: writes a marker into the logs and the session file, so the report "
			"can find that moment. Applies at once.",
			0.0f, 0.0f },
		{ Section, KeyOverlayKey, ConfigValueType::Keybind, DefaultOverlayKey,
			"Shows or hides the live overlay: fps, VRAM, memory, CPU per thread, GPU (with the sidecar), the likely "
			"limit, and Settings A/B results. Hidden at game start. Applies at once.",
			0.0f, 0.0f },
		{ Section, KeyBaselineKey, ConfigValueType::Keybind, DefaultBaselineKey,
			"Settings A/B: records a baseline over the next ABSeconds of play. Applies at once.",
			0.0f, 0.0f },
		{ Section, KeyMeasureKey, ConfigValueType::Keybind, DefaultMeasureKey,
			"Settings A/B: after changing a setting (and closing the menu), records ABSeconds of play and compares "
			"it with the baseline. Applies at once.",
			0.0f, 0.0f },
		{ Section, KeyAbSeconds, ConfigValueType::Integer, "15",
			"Length of a Baseline or Measure recording, in seconds. Restart to apply.",
			3.0f, 300.0f },
	};

	static const ConfigSchema SCHEMA = {
		CONFIG_ENTRIES,
		static_cast<int>(sizeof(CONFIG_ENTRIES) / sizeof(ConfigEntry))
	};

	class Config
	{
	public:
		static void Initialize(IPluginSelf* self)
		{
			s_self = self;
			if (s_self && s_self->config)
			{
				s_self->config->InitializeFromSchema(s_self, &SCHEMA);
			}
		}

		static int ReadInt(const char* key, int fallback)
		{
			return (s_self && s_self->config) ? s_self->config->ReadInt(s_self, Section, key, fallback) : fallback;
		}

		static bool ReadBool(const char* key, bool fallback)
		{
			return (s_self && s_self->config) ? s_self->config->ReadBool(s_self, Section, key, fallback) : fallback;
		}

		static void ReadString(const char* key, char* out, int size, const char* fallback)
		{
			if (!(s_self && s_self->config && s_self->config->ReadString(s_self, Section, key, out, size, fallback)))
			{
				strncpy_s(out, size, fallback, _TRUNCATE);
			}
		}

	private:
		static IPluginSelf* s_self;
	};
}
