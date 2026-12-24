#include "gpu_memory.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <dxgi1_4.h>

#include "plugin_helpers.h"

namespace
{
	IDXGIAdapter3* g_adapter = nullptr;
}

namespace GpuMemory
{
	bool Initialize()
	{
		if (g_adapter)
		{
			return true;
		}
		HMODULE dxgi = ::LoadLibraryW(L"dxgi.dll");
		if (!dxgi)
		{
			LOG_WARN("VRAM tracking off: dxgi.dll could not be loaded");
			return false;
		}
		using CreateFactory1_t = HRESULT(WINAPI*)(REFIID, void**);
		const auto createFactory = reinterpret_cast<CreateFactory1_t>(::GetProcAddress(dxgi, "CreateDXGIFactory1"));
		IDXGIFactory1* factory = nullptr;
		if (!createFactory || FAILED(createFactory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory)
		{
			LOG_WARN("VRAM tracking off: no DXGI factory");
			return false;
		}

		IDXGIAdapter1* best = nullptr;
		SIZE_T bestMemory = 0;
		DXGI_ADAPTER_DESC1 bestDesc = {};
		for (UINT i = 0;; ++i)
		{
			IDXGIAdapter1* adapter = nullptr;
			if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND)
			{
				break;
			}
			DXGI_ADAPTER_DESC1 desc = {};
			if (SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
				&& desc.DedicatedVideoMemory > bestMemory)
			{
				if (best)
				{
					best->Release();
				}
				best = adapter;
				bestMemory = desc.DedicatedVideoMemory;
				bestDesc = desc;
				continue;
			}
			adapter->Release();
		}
		factory->Release();

		if (!best)
		{
			LOG_WARN("VRAM tracking off: no hardware adapter found");
			return false;
		}
		const HRESULT hr = best->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&g_adapter));
		best->Release();
		if (FAILED(hr) || !g_adapter)
		{
			g_adapter = nullptr;
			LOG_WARN("VRAM tracking off: this DXGI has no IDXGIAdapter3 (no video memory query)");
			return false;
		}

		uint64_t usage = 0;
		uint64_t budget = 0;
		char name[128] = {};
		::WideCharToMultiByte(CP_UTF8, 0, bestDesc.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
		if (Query(usage, budget))
		{
			LOG_INFO("VRAM tracking: %s, %llu MB dedicated, budget for this process %llu MB, in use %llu MB",
				name, static_cast<unsigned long long>(bestMemory >> 20),
				static_cast<unsigned long long>(budget >> 20), static_cast<unsigned long long>(usage >> 20));
		}
		else
		{
			LOG_WARN("VRAM tracking: %s found, but its video memory query failed", name);
		}
		return true;
	}

	void Shutdown()
	{
		if (g_adapter)
		{
			g_adapter->Release();
			g_adapter = nullptr;
		}
	}

	bool Query(uint64_t& usage, uint64_t& budget)
	{
		if (!g_adapter)
		{
			return false;
		}
		DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
		if (FAILED(g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
		{
			return false;
		}
		usage = info.CurrentUsage;
		budget = info.Budget;
		return true;
	}
}
