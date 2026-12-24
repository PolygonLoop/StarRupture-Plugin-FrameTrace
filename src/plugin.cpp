#include "plugin.h"

#include <algorithm>
#include <cstring>
#include <string>

#include "collector.h"
#include "overlay.h"
#include "plugin_config.h"
#include "plugin_helpers.h"

static IPluginSelf* g_self = nullptr;

IPluginSelf* GetSelf() { return g_self; }

#ifndef MODLOADER_BUILD_TAG
#define MODLOADER_BUILD_TAG "dev"
#endif

// PLUGIN_MAP_MIGRATED: the plugin reads no game data or game code (it times engine ticks and uses
// Windows functions), so it is safe on any game build. The loader needs this flag to run it after
// a game update.
static PluginInfo s_pluginInfo = {
	"StarFrameTrace",
	MODLOADER_BUILD_TAG,
	"UnbittenStash",
	"Records why frames drop (frame times, slow frames, drops with the busiest threads, memory, VRAM, and "
	"where the game thread was), with a live overlay and Settings A/B tests. Diagnostic only; changes "
	"nothing in the game.",
	PLUGIN_DECLARED_INTERFACE,
	PLUGIN_TARGET_CLIENT,
	PLUGIN_GAME_BUILT_CL,
	PLUGIN_MAP_MIGRATED
};

static bool g_tickRegistered = false;
static bool g_shutdownRegistered = false;
static bool g_commandRegistered = false;
static char g_markerKey[64] = {};
static char g_overlayKey[64] = {};
static char g_baselineKey[64] = {};
static char g_measureKey[64] = {};

static void OnEngineTick(float /*deltaSeconds*/)
{
	Collector::OnGameTick();
}

static void OnEngineShutdown()
{
	Collector::Stop(); // writes the session summary while the logger is still up
}

static void OnMarkerKey(EModKey /*key*/, EModKeyEvent /*event*/)
{
	Collector::AddMarker("key", "");
}

static void OnOverlayKey(EModKey /*key*/, EModKeyEvent /*event*/)
{
	Overlay::Toggle(g_self ? g_self->hooks : nullptr);
}

static void OnBaselineKey(EModKey /*key*/, EModKeyEvent /*event*/)
{
	Collector::RequestAb(Collector::AbKind::Baseline);
}

static void OnMeasureKey(EModKey /*key*/, EModKeyEvent /*event*/)
{
	Collector::RequestAb(Collector::AbKind::Measure);
}

struct KeyBinding
{
	char* combo;
	PluginKeybindCallback callback;
};

static KeyBinding g_bindings[] = {
	{ g_markerKey, &OnMarkerKey },
	{ g_overlayKey, &OnOverlayKey },
	{ g_baselineKey, &OnBaselineKey },
	{ g_measureKey, &OnMeasureKey },
};

// ---- console: "frametrace" (alias "ft") ----

struct ConsoleContext
{
	IPluginConsole* console;
	PluginConsoleSink sink;
};

static void ConsoleLine(const char* text, void* context)
{
	auto* c = static_cast<ConsoleContext*>(context);
	c->console->Write(c->sink, PluginConsoleLineKind::Output, text);
}

static void OnConsoleCommand(const char* const* argv, int argc, PluginConsoleSink sink, void* /*userData*/)
{
	IPluginConsole* console = g_self && g_self->hooks ? g_self->hooks->Console : nullptr;
	if (!console)
	{
		return;
	}
	ConsoleContext context{ console, sink };
	const char* sub = argc >= 2 ? argv[1] : "status";

	if (_stricmp(sub, "mark") == 0 || _stricmp(sub, "m") == 0)
	{
		std::string text;
		for (int i = 2; i < argc; ++i)
		{
			if (!text.empty())
			{
				text += ' ';
			}
			text += argv[i];
		}
		Collector::AddMarker("console", text.c_str());
		console->Write(sink, PluginConsoleLineKind::Output, "Marker added");
		return;
	}
	if (_stricmp(sub, "status") == 0)
	{
		Collector::DescribeStatus(&ConsoleLine, &context);
		return;
	}
	if (_stricmp(sub, "baseline") == 0)
	{
		Collector::RequestAb(Collector::AbKind::Baseline);
		console->Write(sink, PluginConsoleLineKind::Output, "Baseline requested");
		return;
	}
	if (_stricmp(sub, "measure") == 0)
	{
		Collector::RequestAb(Collector::AbKind::Measure);
		console->Write(sink, PluginConsoleLineKind::Output, "Measure requested");
		return;
	}
	if (_stricmp(sub, "label") == 0)
	{
		std::string text;
		for (int i = 2; i < argc; ++i)
		{
			if (!text.empty())
			{
				text += ' ';
			}
			text += argv[i];
		}
		Collector::SetAbLabel(text.c_str());
		console->Write(sink, PluginConsoleLineKind::Output, "Label set for the next Measure");
		return;
	}
	if (_stricmp(sub, "overlay") == 0)
	{
		Overlay::Toggle(g_self ? g_self->hooks : nullptr);
		return;
	}
	console->Write(sink, PluginConsoleLineKind::Notice, "frametrace status          what is being recorded, fps, drops, sampler cost");
	console->Write(sink, PluginConsoleLineKind::Notice, "frametrace mark [text]     a marker in the logs and the session file");
	console->Write(sink, PluginConsoleLineKind::Notice, "frametrace overlay         show or hide the live overlay");
	console->Write(sink, PluginConsoleLineKind::Notice, "frametrace baseline        Settings A/B: record a baseline");
	console->Write(sink, PluginConsoleLineKind::Notice, "frametrace measure         Settings A/B: record and compare with the baseline");
	console->Write(sink, PluginConsoleLineKind::Notice, "frametrace label <text>    name the next Measure result");
}

static void RegisterConsole()
{
	IPluginConsole* console = g_self->hooks ? g_self->hooks->Console : nullptr;
	if (!console)
	{
		return;
	}
	PluginConsoleCommandDesc desc = {};
	desc.name = "frametrace";
	desc.aliases = "ft";
	desc.usage = "frametrace [status | mark [text] | overlay | baseline | measure | label <text>]";
	desc.help = "StarFrameTrace: status, markers, overlay, Settings A/B";
	desc.handler = &OnConsoleCommand;
	desc.userData = nullptr;
	desc.gameThread = false; // reads counters and queues a marker; no engine state
	g_commandRegistered = console->RegisterCommand(g_self, &desc);
	if (!g_commandRegistered)
	{
		LOG_WARN("Console command 'frametrace' is taken; use the marker key instead");
	}
}

extern "C" {

	__declspec(dllexport) PluginInfo* GetPluginInfo()
	{
		return &s_pluginInfo;
	}

	__declspec(dllexport) bool PluginInit(IPluginSelf* self)
	{
		g_self = self;

		// The loader runs a plugin built against another game build's SDK only if PluginInit takes
		// the Game-SDK globals from the loader. This plugin uses no game data; it asks and ignores
		// the answer.
		if (self->hooks && self->hooks->Engine && self->hooks->Engine->GetSdkGlobals)
		{
			(void)self->hooks->Engine->GetSdkGlobals();
		}

		using namespace PluginConfig;
		Config::Initialize(self);
		Collector::Settings settings;
		settings.slowFrameMs = Config::ReadInt(KeySlowFrameMs, settings.slowFrameMs);
		settings.dropFps = Config::ReadInt(KeyDropFps, settings.dropFps);
		settings.summarySeconds = Config::ReadInt(KeySummarySeconds, settings.summarySeconds);
		settings.slowFrameLogLimit = Config::ReadInt(KeySlowFrameLogLimit, settings.slowFrameLogLimit);
		settings.sampleGameThread = Config::ReadBool(KeySampleGameThread, settings.sampleGameThread);
		settings.sampleRateHz = Config::ReadInt(KeySampleRateHz, settings.sampleRateHz);
		settings.stackDepth = Config::ReadInt(KeyStackDepth, settings.stackDepth);
		settings.baselineEvery = Config::ReadInt(KeyBaselineEvery, settings.baselineEvery);
		settings.trackThreads = Config::ReadBool(KeyTrackThreads, settings.trackThreads);
		settings.trackMemory = Config::ReadBool(KeyTrackMemory, settings.trackMemory);
		settings.keepSessions = Config::ReadInt(KeyKeepSessions, settings.keepSessions);
		settings.abSeconds = Config::ReadInt(KeyAbSeconds, settings.abSeconds);
		Config::ReadString(KeyMarkerKey, g_markerKey, sizeof(g_markerKey), DefaultMarkerKey);
		Config::ReadString(KeyOverlayKey, g_overlayKey, sizeof(g_overlayKey), DefaultOverlayKey);
		Config::ReadString(KeyBaselineKey, g_baselineKey, sizeof(g_baselineKey), DefaultBaselineKey);
		Config::ReadString(KeyMeasureKey, g_measureKey, sizeof(g_measureKey), DefaultMeasureKey);

		LOG_INFO("%s %s starting (SlowFrameMs=%d DropFps=%d SummarySeconds=%d SampleGameThread=%d SampleRateHz=%d "
			"StackDepth=%d BaselineEvery=%d TrackThreads=%d TrackMemory=%d KeepSessions=%d ABSeconds=%d)",
			s_pluginInfo.name, s_pluginInfo.version, settings.slowFrameMs, settings.dropFps, settings.summarySeconds,
			settings.sampleGameThread ? 1 : 0, settings.sampleRateHz, settings.stackDepth, settings.baselineEvery,
			settings.trackThreads ? 1 : 0, settings.trackMemory ? 1 : 0, settings.keepSessions, settings.abSeconds);

		if (!Collector::Start(settings, s_pluginInfo.version))
		{
			return true; // logged; the plugin stays loaded and does nothing
		}

		if (self->hooks && self->hooks->Engine)
		{
			if (self->hooks->Engine->RegisterOnTick)
			{
				self->hooks->Engine->RegisterOnTick(&OnEngineTick);
				g_tickRegistered = true;
			}
			if (self->hooks->Engine->RegisterOnShutdown)
			{
				self->hooks->Engine->RegisterOnShutdown(&OnEngineShutdown);
				g_shutdownRegistered = true;
			}
		}
		if (!g_tickRegistered)
		{
			LOG_ERROR("No engine tick from the mod loader: frame times can't be recorded");
		}
		if (self->hooks && self->hooks->Input && self->hooks->Input->RegisterKeybindByName)
		{
			// The loader re-registers these when a key is changed on the config page.
			for (const KeyBinding& binding : g_bindings)
			{
				if (binding.combo[0])
				{
					self->hooks->Input->RegisterKeybindByName(binding.combo, EModKeyEvent::Pressed, binding.callback);
				}
			}
			LOG_INFO("Keys: marker %s, overlay %s, A/B baseline %s, measure %s (console: frametrace help)",
				g_markerKey, g_overlayKey, g_baselineKey, g_measureKey);
		}
		Overlay::Register(self->hooks);
		RegisterConsole();
		return true;
	}

	__declspec(dllexport) void PluginShutdown()
	{
		if (!g_self)
		{
			return;
		}
		IPluginHooks* hooks = g_self->hooks;
		if (g_tickRegistered && hooks && hooks->Engine)
		{
			hooks->Engine->UnregisterOnTick(&OnEngineTick);
		}
		if (g_shutdownRegistered && hooks && hooks->Engine)
		{
			hooks->Engine->UnregisterOnShutdown(&OnEngineShutdown);
		}
		if (hooks && hooks->Input && hooks->Input->UnregisterKeybindByName)
		{
			for (const KeyBinding& binding : g_bindings)
			{
				if (binding.combo[0])
				{
					hooks->Input->UnregisterKeybindByName(binding.combo, EModKeyEvent::Pressed, binding.callback);
				}
			}
		}
		Overlay::Unregister(hooks);
		if (g_commandRegistered && hooks && hooks->Console)
		{
			hooks->Console->UnregisterAllCommands(g_self);
		}
		g_tickRegistered = g_shutdownRegistered = g_commandRegistered = false;

		Collector::Stop();
		g_self = nullptr;
	}

} // extern "C"
