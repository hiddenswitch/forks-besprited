// Copyright (C) 2026 Veritaware
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#ifdef __EMSCRIPTEN__
#include <atomic>
#include <string>
namespace app
{
// A browser iframe owns one project. Only the editor thread touches its model.
inline std::atomic<bool> sharedProject{false};
void sendDocumentIntent(const std::string& json);
}
#endif
