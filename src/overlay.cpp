#include "overlay.h"

#include <cstdio>

#include "collector.h"
#include "plugin_helpers.h"

namespace
{
	WidgetHandle g_widget = nullptr;
	bool g_visible = false;

	struct Color
	{
		float r, g, b;
	};
	constexpr Color kGood{ 0.45f, 0.85f, 0.45f };
	constexpr Color kWarn{ 0.95f, 0.80f, 0.30f };
	constexpr Color kBad{ 0.95f, 0.40f, 0.35f };
	constexpr Color kDim{ 0.65f, 0.65f, 0.65f };

	void Colored(IModLoaderImGui* ui, const Color& c, const char* text)
	{
		ui->TextColored(c.r, c.g, c.b, 1.0f, text);
	}

	const Color& Grade(double value, double warnAt, double badAt)
	{
		// Higher is worse.
		return value >= badAt ? kBad : (value >= warnAt ? kWarn : kGood);
	}

	void Render(IModLoaderImGui* ui)
	{
		Collector::OverlayData d;
		Collector::GetOverlayData(d);
		char text[256];

		if (!d.recording)
		{
			ui->Text("StarFrameTrace is not recording (see the mod loader log).");
			return;
		}
		// Wrap at a fixed width, so the auto-sizing window doesn't grow sideways with long labels.
		ui->PushTextWrapPos(ui->GetFontSize() * 30.0f);

		// Frame rate
		std::snprintf(text, sizeof(text), "%.0f fps", d.fps1s);
		Colored(ui, d.fps1s >= 50 ? kGood : (d.fps1s >= 30 ? kWarn : kBad), text);
		ui->SameLine(0.0f, -1.0f);
		std::snprintf(text, sizeof(text), "  p99 %.1f ms, worst %.0f ms (last 5 s)", d.p99Ms5s, d.worstMs5s);
		ui->Text(text);

		// Memory
		if (d.haveVram && d.budgetMB > 0)
		{
			const double share = d.vramMB / d.budgetMB;
			std::snprintf(text, sizeof(text), "VRAM %.2f / %.2f GB (%.0f%% of budget)", d.vramMB / 1024.0, d.budgetMB / 1024.0, share * 100.0);
			Colored(ui, share >= 0.95 ? kBad : (share >= 0.85 ? kWarn : kGood), text);
			if (d.haveBaseline)
			{
				ui->SameLine(0.0f, -1.0f);
				std::snprintf(text, sizeof(text), "  %+.0f MB vs baseline", d.vramMB - d.baselineVramMB);
				Colored(ui, kDim, text);
			}
		}
		else
		{
			Colored(ui, kDim, "VRAM: no data");
		}
		std::snprintf(text, sizeof(text), "Memory %.1f GB", d.wsMB / 1024.0);
		ui->Text(text);

		// CPU
		ui->SeparatorText("CPU (share of one core)");
		std::snprintf(text, sizeof(text), "Game thread %.0f%%", d.gtPct);
		Colored(ui, Grade(d.gtPct, 70, 88), text);
		ui->SameLine(0.0f, -1.0f);
		std::snprintf(text, sizeof(text), "   Render thread %.0f%%", d.rtPct);
		Colored(ui, Grade(d.rtPct, 70, 88), text);
		ui->SameLine(0.0f, -1.0f);
		std::snprintf(text, sizeof(text), "   RHI %.0f%%", d.rhiPct);
		Colored(ui, Grade(d.rhiPct, 70, 88), text);
		if (d.otherName[0])
		{
			std::snprintf(text, sizeof(text), "Busiest other: %s %.0f%%", d.otherName, d.otherPct);
			Colored(ui, kDim, text);
		}

		// GPU and VM (sidecar)
		ui->SeparatorText("GPU");
		if (d.gpuFresh && d.gpuUtil >= 0)
		{
			std::snprintf(text, sizeof(text), "Load %.0f%%", d.gpuUtil);
			Colored(ui, Grade(d.gpuUtil, 85, 97), text);
			ui->SameLine(0.0f, -1.0f);
			std::snprintf(text, sizeof(text), "   %.0f MHz, %.0f C, %.0f W", d.gpuClockMHz, d.gpuTempC, d.gpuPowerW);
			ui->Text(text);
			const unsigned long long costly = d.gpuThrottle & 0xECull; // power cap, slowdowns, thermal, power brake
			if (costly)
			{
				Colored(ui, kWarn, (d.gpuThrottle & 0x60ull) ? "Throttling: thermal" : "Throttling: power limit or slowdown");
			}
		}
		else if (d.gpuFresh)
		{
			Colored(ui, kDim, "Sidecar running, but nvidia-smi gave no GPU numbers");
		}
		else
		{
			Colored(ui, kDim, "No GPU data: start tools/frametrace_sidecar.py on the Linux side");
		}
		if (d.gpuFresh && d.stealPct >= 0)
		{
			std::snprintf(text, sizeof(text), "VM steal %.1f%%, I/O wait %.1f%%", d.stealPct, d.iowaitPct);
			Colored(ui, d.stealPct >= 5 ? kBad : (d.stealPct >= 1 ? kWarn : kDim), text);
		}

		ui->Separator();
		std::snprintf(text, sizeof(text), "Likely limit: %s", d.limit);
		ui->Text(text);

		// Settings A/B
		ui->SeparatorText("Settings A/B");
		if (d.abPhase != 0)
		{
			std::snprintf(text, sizeof(text), "%s: recording, %.0f s left. Keep playing, same spot and view.",
				d.abPhase == 1 ? "Baseline" : "Measure", d.abRemaining);
			Colored(ui, kWarn, text);
		}
		else
		{
			if (ui->SmallButton("Baseline"))
			{
				Collector::RequestAb(Collector::AbKind::Baseline);
			}
			ui->SameLine(0.0f, -1.0f);
			if (ui->SmallButton("Measure"))
			{
				Collector::RequestAb(Collector::AbKind::Measure);
			}
			ui->SameLine(0.0f, -1.0f);
			Colored(ui, kDim, d.haveBaseline ? "baseline set" : "no baseline yet");
		}
		for (int i = 0; i < d.resultCount; ++i)
		{
			const Collector::AbResultView& r = d.results[i];
			ui->PushIDInt(i);
			ui->Text(r.label);
			std::snprintf(text, sizeof(text), "  fps %.1f -> %.1f (%+.1f)   p99 %.1f -> %.1f ms   VRAM %+.0f MB",
				r.fpsBase, r.fpsNew, r.fpsNew - r.fpsBase, r.p99Base, r.p99New, r.vramNewMB - r.vramBaseMB);
			Colored(ui, r.fpsNew >= r.fpsBase - 1 ? kGood : kWarn, text);
			std::snprintf(text, sizeof(text), "  game thread %.0f -> %.0f%%   render %.0f -> %.0f%%", r.gtBase, r.gtNew, r.rtBase, r.rtNew);
			Colored(ui, kDim, text);
			if (r.gpuNew >= 0 && r.gpuBase >= 0)
			{
				std::snprintf(text, sizeof(text), "  GPU %.0f -> %.0f%%", r.gpuBase, r.gpuNew);
				Colored(ui, kDim, text);
			}
			ui->PopID();
		}
		ui->PopTextWrapPos();
	}

	// No fixed size: the window fits its contents (ImGuiWindowFlags_AlwaysAutoResize = 1 << 6), and
	// long lines wrap at a fixed width (see Render). Placed top left the first time; it can be dragged.
	constexpr int kAlwaysAutoResize = 1 << 6;
	const PluginWindowHints kHints = { 0.0f, 0.0f, 24.0f, 96.0f, 0.0f, 0.0f, 1, 1, kAlwaysAutoResize };
	const PluginWidgetDesc kWidget = { "StarFrameTrace", &Render, &kHints };
}

namespace Overlay
{
	void Register(IPluginHooks* hooks)
	{
		if (!hooks || !hooks->UI || !hooks->UI->RegisterWidget)
		{
			LOG_INFO("No overlay on this build (the mod loader's UI is off or unavailable)");
			return;
		}
		g_widget = hooks->UI->RegisterWidget(&kWidget);
		if (g_widget && hooks->UI->SetWidgetVisible)
		{
			hooks->UI->SetWidgetVisible(g_widget, false);
		}
		g_visible = false;
	}

	void Unregister(IPluginHooks* hooks)
	{
		if (g_widget && hooks && hooks->UI && hooks->UI->UnregisterWidget)
		{
			hooks->UI->UnregisterWidget(g_widget);
		}
		g_widget = nullptr;
	}

	void Toggle(IPluginHooks* hooks)
	{
		if (!g_widget || !hooks || !hooks->UI || !hooks->UI->SetWidgetVisible)
		{
			return;
		}
		g_visible = !g_visible;
		hooks->UI->SetWidgetVisible(g_widget, g_visible);
	}
}
