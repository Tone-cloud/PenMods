// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "tweaker/DimDisplay.h"

#include "common/Event.h"
#include "mod/Config.h"

#include <QFile>
#include <QQmlContext>
#include <QQuickView>

namespace mod {

namespace {

constexpr auto NODE = "/sys/class/backlight/backlight/brightness";

// 供应商那一档：滑杆拉到最低时实测 sysfs 为 15/255。
constexpr int VENDOR_FLOOR = 15;
// 再压一档：5/255 在本机实测显示正常，比 15 暗约 3 倍，夜间可用。
constexpr int DIMMED_FLOOR = 5;

int clampBrightness(int value) { return value < 1 ? 1 : (value > 255 ? 255 : value); }

} // namespace

DimDisplay::DimDisplay() : Logger("DimDisplay") {
    const auto cfg = Config::getInstance().read("display");
    if (cfg.is_object()) {
        mEnabled    = cfg.value("dimAtMinimum", true);
        mBrightness = cfg.value("brightness", 0);
    }
    if (mBrightness < 0 || mBrightness > 255) mBrightness = 0;

    connect(&Event::getInstance(), &Event::beforeUiInitialization, [this](QQuickView&, QQmlContext* context) {
        context->setContextProperty("brightnessControl", this);
    });

    connect(&Event::getInstance(), &Event::uiCompleted, this, [this] {
        info(
            "背光：自定义值={}，最低档下探={}（{} -> {}/255）",
            mBrightness,
            mEnabled ? "开启" : "关闭",
            VENDOR_FLOOR,
            DIMMED_FLOOR
        );
        if (mBrightness > 0) {
            writeBrightness(mBrightness);
            emit brightnessChanged();
        }
    });
}

int  DimDisplay::brightness() const { return mBrightness; }
bool DimDisplay::enabled() const { return mEnabled; }

int DimDisplay::current() const {
    int value = -1;
    if (!readBrightness(value)) return -1;
    return value;
}

void DimDisplay::setBrightness(int value) {
    if (value < 0) value = 0;
    if (value > 255) value = 255;
    if (mBrightness == value) return;

    mBrightness = value;
    auto cfg    = Config::getInstance().read("display");
    if (cfg.is_null() || !cfg.is_object()) cfg = json::object();
    cfg["brightness"] = mBrightness;
    Config::getInstance().write("display", std::move(cfg), true);

    if (mBrightness > 0) {
        writeBrightness(mBrightness);
        info("自定义亮度：{}/255", mBrightness);
    } else {
        info("自定义亮度已关闭，跟随系统");
    }
    emit brightnessChanged();
}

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
    file.write(QByteArray::number(clampBrightness(value)));
}

void DimDisplay::tick() {
    int current = 0;
    if (!readBrightness(current)) return;

    // 自定义亮度优先：供应商每次写完都压回我们的值（重启/亮屏/它自己回写都不丢）。
    if (mBrightness > 0) {
        if (current != mBrightness) {
            writeBrightness(mBrightness);
            int after = 0;
            if (readBrightness(after) && after == mBrightness) {
                debug("供应商写入 {}，已恢复自定义亮度 {}/255", current, mBrightness);
            }
        }
        return;
    }

    if (!mEnabled) return;
    // 跟随系统时只处理「供应商最低档」这一小段。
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
// （它们直接写 6..15 的细调值），也会和供应商形成 15/5 的闪烁。所以挂住它的 setter：
// 自定义亮度生效时压回自定义值；否则只在供应商写到最低档时压到 5/255。
//
// ⚠️ 不要挂 _ZN14YDeviceManager16setLcdBrightnessEi（0x4dd590）：那是个很短的 thunk，
// 下一个函数就在 +8（0x4dd598）。Dobby 在 arm64 上要覆写 16 字节前导，会把相邻函数
// 入口一起改掉 —— 实测启动即 SIGSEGV（crash.log: pc=0x4dd598, addr=0x411118），
// 更新中心的健康检查随即回滚。只挂 YSettingManager 与 YDeviceManagerPrivate 即可。
PEN_HOOK(void, _ZN15YSettingManager16setLcdBrightnessEi, uint64 self, int value) {
    origin(self, value);
    mod::DimDisplay::getInstance().onVendorWrite();
}


PEN_HOOK(void, _ZN21YDeviceManagerPrivate16setLcdBrightnessEi, uint64 self, int value) {
    origin(self, value);
    mod::DimDisplay::getInstance().onVendorWrite();
}
