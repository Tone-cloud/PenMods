// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "tweaker/DimDisplay.h"

#include "common/Event.h"
#include "mod/Config.h"

#include <QFile>
#include <QTimer>

namespace mod {

namespace {

constexpr auto NODE = "/sys/class/backlight/backlight/brightness";

// 供应商那一档：滑杆拉到最低时实测 sysfs 为 15/255。
constexpr int VENDOR_FLOOR = 15;
// 再压一档：5/255 在本机实测显示正常，比 15 暗约 3 倍，夜间可用。
constexpr int DIMMED_FLOOR = 5;

constexpr int POLL_MS = 2000;

} // namespace

DimDisplay::DimDisplay() : Logger("DimDisplay") {
    const auto cfg = Config::getInstance().read("display");
    if (cfg.is_object()) mEnabled = cfg.value("dimAtMinimum", true);

    connect(&Event::getInstance(), &Event::uiCompleted, this, [this] {
        // 启动时供应商刚按它自己的配置写过背光，先立刻核对一次。
        tick();
        if (!mTimer) {
            mTimer = new QTimer(this);
            mTimer->setInterval(POLL_MS);
            connect(mTimer, &QTimer::timeout, this, &DimDisplay::tick);
        }
        mTimer->start();
        info("最低亮度下探：{}（{} -> {}/255）", mEnabled ? "开启" : "关闭", VENDOR_FLOOR, DIMMED_FLOOR);
    });
}

bool DimDisplay::enabled() const { return mEnabled; }

void DimDisplay::setEnabled(bool value) {
    if (mEnabled == value) return;

    mEnabled = value;
    auto cfg = Config::getInstance().read("display");
    if (cfg.is_null() || !cfg.is_object()) cfg = json::object();
    cfg["dimAtMinimum"] = mEnabled;
    Config::getInstance().write("display", std::move(cfg), true);

    tick();
    emit stateChanged();
}

bool DimDisplay::readBrightness(int& value) const {
    QFile file(NODE);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return false;
    bool      ok  = false;
    const int got = file.readAll().trimmed().toInt(&ok);
    if (!ok) return false;
    value = got;
    return true;
}

void DimDisplay::writeBrightness(int value) {
    QFile file(NODE);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate)) {
        debug("写入背光失败：{}", NODE);
        return;
    }
    file.write(QByteArray::number(value));
}

void DimDisplay::tick() {
    if (!mEnabled) return;

    int current = 0;
    if (!readBrightness(current)) return;

    // 只在「供应商最低档」这一小段动作：> 15 是用户自己调高的档位，<= 5 说明已经压过了。
    if (current <= DIMMED_FLOOR || current > VENDOR_FLOOR) return;

    writeBrightness(DIMMED_FLOOR);

    int after = 0;
    if (readBrightness(after) && after < current) {
        info("背光 {} -> {}/255（供应商最低档再下探）", current, after);
    }
}

void DimDisplay::onVendorWrite() { tick(); }

} // namespace mod

// 供应商在启动、亮屏、UI 刷新时会重新写一遍背光（实测最低档写下 15 后 6 秒内还会被
// 另一条路径覆盖成自己的设置值）。只靠定时器会在 15 与 5 之间闪；所以直接挂住两个
// setter，让「压到 5」永远排在供应商写入之后。tick() 是幂等的（5 不再改）。
PEN_HOOK(void, _ZN15YSettingManager16setLcdBrightnessEi, uint64 self, int value) {
    origin(self, value);
    mod::DimDisplay::getInstance().onVendorWrite();
}

PEN_HOOK(void, _ZN21YDeviceManagerPrivate16setLcdBrightnessEi, uint64 self, int value) {
    origin(self, value);
    mod::DimDisplay::getInstance().onVendorWrite();
}
