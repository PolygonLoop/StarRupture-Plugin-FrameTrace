#pragma once

#include "plugin_interface.h"

// The live window: frame rate, VRAM, memory, CPU per thread, GPU (with the sidecar), what most
// likely limits the frame rate, and Settings A/B results. Drawn by the mod loader's overlay every
// frame while visible, so it stays on screen over the game's own settings menu.
namespace Overlay
{
	void Register(IPluginHooks* hooks);   // hidden until toggled
	void Unregister(IPluginHooks* hooks);
	void Toggle(IPluginHooks* hooks);
}
