// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// PushFPS 4.7: Native mode. The page and Settings read one object (ui/PushNativeMode.h), made the first
// time QML asks for it. It has no parent: its life is the bridge's (QmlPlayerBridge_p.h nativeMode).
#include "../QmlPlayerBridge_p.h"

namespace veyra::ui {

QObject* QmlPlayerBridge::pushNativeModel() const {
    if (!impl_->nativeMode) impl_->nativeMode = std::make_unique<PushNativeMode>();
    return impl_->nativeMode.get();
}

}  // namespace veyra::ui
