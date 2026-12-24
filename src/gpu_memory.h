#pragma once

#include <cstdint>

// Video memory in use against the budget the driver gives this process, through DXGI
// (IDXGIAdapter3::QueryVideoMemoryInfo). Under Proton, DXVK's DXGI answers it. Running near
// the budget on an 8 GB card makes the driver move textures in and out of video memory, which
// shows up as sudden frame drops.
namespace GpuMemory
{
	// Picks the adapter with the most dedicated memory and logs its name and budget.
	bool Initialize();
	void Shutdown();

	// Current usage and budget of local (on-card) video memory, in bytes. False if unavailable.
	bool Query(uint64_t& usage, uint64_t& budget);
}
