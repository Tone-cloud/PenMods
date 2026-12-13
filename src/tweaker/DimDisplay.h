// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

#include "common/service/Logger.h"

namespace mod {

/**
 * @brief 背光控制。
 *
 * 两件事：
 * 1) **自定义亮度 1..255**（`display.brightness`，0 = 跟随系统）：直接写
 *    /sys/class/backlight/backlight/brightness，并在供应商每次重写背光之后（挂住三个
 *    setter）重新压回该值，因此重启、亮屏、供应商自己回写都不会把它冲掉。
 * 2) **最低档再下探**（`display.dimAtMinimum`，默认 true）：自定义亮度为 0 时，供应商
 *    滑杆最低档是 15/255，实测 5/255 仍正常显示，所以在它写完之后压到 5。
 *
 * 不轮询 sysfs：直接写 sysfs 的工具（第三方亮度插件）设的 6..15 不会被我们改掉。
 */
class DimDisplay : public QObject, public Singleton<DimDisplay>, private Logger {
    Q_OBJECT

    Q_PROPERTY(int brightness READ brightness WRITE setBrightness NOTIFY brightnessChanged)

public:
    /// 自定义亮度，0 表示跟随系统。
    [[nodiscard]] int brightness() const;

    void setBrightness(int value);

    /// 当前 sysfs 实际背光值（1..255），失败返回 -1。
    Q_INVOKABLE [[nodiscard]] int current() const;

    [[nodiscard]] bool enabled() const;

    void setEnabled(bool value);

    /// 供应商刚写完背光后调用：按当前策略重新核对一次。
    void onVendorWrite();

signals:

    void brightnessChanged();
    void stateChanged();

private:
    friend Singleton<DimDisplay>;
    explicit DimDisplay();

    void tick();
    bool readBrightness(int& value) const;
    void writeBrightness(int value);

    int  mBrightness = 0;   // 0 = 跟随系统
    bool mEnabled = true;   // 最低档再下探
    bool mLoggedFirstCall = false;
};

} // namespace mod
