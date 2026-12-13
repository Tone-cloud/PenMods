// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "tweaker/DimDisplay.h"

#include "common/Event.h"
#include "mod/Config.h"

#include <QFile>

namespace mod {

namespace {

constexpr auto NODE = "/sys/class/backlight/backlight/brightness";

// 供应商那一档：滑杆拉到最低时实测 sysfs 为 15/255。
constexpr int VENDOR_FLOOR = 15;
// 再压一档：5/255 在本机实测显示正常，比 15 暗约 3 倍，夜间可用。
constexpr int DIMMED_FLOOR = 5;

} // namespace

DimDisplay::DimDisplay() : Logger("DimDisplay") {
    const auto cfg = Config::getInstance().read("display");
    if (cfg.is_object()) mEnabled = cfg.value("dimAtMinimum", true);

    connect(&Event::getInstance(), &Event::uiCompleted, this, [this] {
        info("最低亮度下探：{}（供应商最低档 {} -> {}/255）", mEnabled ? "开启" : "关闭", VENDOR_FLOOR, DIMMED_FLOOR);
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

void DimDisplay::onVendorWrite() {
    if (!mLoggedFirstCall) {
        int now = 0;
        if (readBrightness(now)) {
            // 一次性的「钩子真的生效了」证据：日志里出现这行说明 setter 已被接管。
            info("亮度钩子已生效（首次调用，当前背光 {}/255）", now);
            mLoggedFirstCall = true;
        }
    }
    tick();
}

} // namespace mod

// 供应商在启动、亮屏、切换亮度时会重写背光，单靠 sysfs 轮询既会误伤第三方亮度插件
// （它们直接写 6..15 的细调值），也会和供应商形成 15/5 的闪烁。所以改为挂住三个
// setter：只在供应商把背光写成最低档时，紧接着压到 5/255。tick() 幂等。
PEN_HOOK(void, _ZN15YSettingManager16setLcdBrightnessEi, uint64 self, int value) {
    origin(self, value);
    mod::DimDisplay::getInstance().onVendorWrite();
}

PEN_HOOK(void, _ZN14YDeviceManager16setLcdBrightnessEi, uint64 self, int value) {
    origin(self, value);
    mod::DimDisplay::getInstance().onVendorWrite();
}

PEN_HOOK(void, _ZN21YDeviceManagerPrivate16setLcdBrightnessEi, uint64 self, int value) {
    origin(self, value);
    mod::DimDisplay::getInstance().onVendorWrite();
}
