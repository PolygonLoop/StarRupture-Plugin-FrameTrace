#pragma once

#include "plugin_interface.h"

// The plugin's IPluginSelf, set in PluginInit and cleared in PluginShutdown.
IPluginSelf* GetSelf();

inline IPluginHooks* GetHooks() { auto* s = GetSelf(); return s ? s->hooks : nullptr; }

#define LOG_DEBUG(format, ...) if (auto s = GetSelf()) s->logger->Debug(s, format, ##__VA_ARGS__)
#define LOG_INFO(format, ...)  if (auto s = GetSelf()) s->logger->Info (s, format, ##__VA_ARGS__)
#define LOG_WARN(format, ...)  if (auto s = GetSelf()) s->logger->Warn (s, format, ##__VA_ARGS__)
#define LOG_ERROR(format, ...) if (auto s = GetSelf()) s->logger->Error(s, format, ##__VA_ARGS__)
