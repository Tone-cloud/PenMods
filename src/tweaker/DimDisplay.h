// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "common/service/Logger.h"

namespace mod {

/**
 * @brief 最低亮度再压一档。
 *
 * 供应商的亮度滑杆是 0..100，最低档落到 sysfs 的 15/255；实测这颗屏在 5/255 下仍能
 * 正常显示，夜间明显更暗。所以在「用户已经拉到供应商最低档」时把背光再压到 5/255，
 * 其它档位一律不动。
 *
 * 只挂供应商的亮度 setter（YSettingManager / YDeviceManager / YDeviceManagerPrivate），
 * 在它写完之后立刻核对。**不轮询 sysfs**：直接写 sysfs 的工具（例如第三方亮度插件）
 * 把值设成 6..15 时不能被我们改掉。
 *
 * 开关：配置 display.dimAtMinimum（默认 true）。
 */
class DimDisplay : public QObject, public Singleton<DimDisplay>, private Logger {
    Q_OBJECT

public:
    [[nodiscard]] bool enabled() const;

    void setEnabled(bool value);

    /// 供应商刚写完背光后调用：立刻按同一套规则再核对一次，避免出现 15 闪一下再变 5。
    void onVendorWrite();

signals:

    void stateChanged();

private:
    friend Singleton<DimDisplay>;
    explicit DimDisplay();

    void tick();
    bool readBrightness(int& value) const;
    void writeBrightness(int value);

    bool mEnabled = true;
    bool mLoggedFirstCall = false;
};

} // namespace mod
