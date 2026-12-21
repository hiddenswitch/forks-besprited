// Copyright (C) 2026 Veritaware
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#ifdef __EMSCRIPTEN__
#include <atomic>
#include <string>
namespace app
{
// Only the editor thread touches the selected native document.
inline bool sharedViewer = false;
inline int sharedSlot = 0;
inline std::atomic<bool> sharedProject{false};
void sendDocumentIntent(const std::string& json);
}
#endif
