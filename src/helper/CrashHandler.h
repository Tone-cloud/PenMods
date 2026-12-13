// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#pragma once

namespace mod::helper {

// 记录导致进程退出的崩溃现场，方便定位「莫名崩溃」：
//   SIGSEGV / SIGABRT / SIGBUS / SIGILL / SIGFPE 触发时，往
//   /userdisk/PenMods/crash.log 追加
//     - 时间、pid、tid、信号、si_code、出错地址
//     - aarch64 的 pc / lr
//     - 栈回溯（backtrace_symbols_fd）
//     - /proc/self/maps（配合地址即可离线 addr2line 到具体 .so）
// 写完恢复 SIG_DFL 并重新抛出同一个信号，进程的退出方式与没有本处理时一致，
// 守护进程/崩溃自愈逻辑不受影响。
//
// 在 BeforeMain() 里尽早调用：越早，能覆盖到的启动阶段越多。注意如果宿主程序
// 之后自己安装同名信号处理函数，会覆盖这里；这种情况需要重新安装。
void installCrashHandler();

} // namespace mod::helper
