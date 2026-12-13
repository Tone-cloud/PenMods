// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 */

#include "helper/CrashHandler.h"

#include <cerrno>
#include <csignal>
#include <cstring>

#include <execinfo.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

namespace mod::helper {
namespace {

// 崩溃日志集中在 /userdisk（掉电保存），只保留最近 256 KiB：
// 反复崩溃时旧现场会被滚掉，但绝不会把分区写满。
constexpr const char* kCrashLog = "/userdisk/PenMods/crash.log";
constexpr off_t       kMaxBytes = 256 * 1024;
constexpr int         kMaxFrames = 24;

// 信号处理里只允许异步信号安全的操作：write / open / close / time。
sig_atomic_t g_busy = 0;

void writeRaw(int fd, const char* data, size_t len) {
    while (len > 0) {
        const ssize_t n = ::write(fd, data, len);
        if (n > 0) {
            data += n;
            len  -= (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return;
    }
}

void writeStr(int fd, const char* text) { writeRaw(fd, text, std::strlen(text)); }

void writeDec(int fd, long long value) {
    if (value < 0) {
        writeRaw(fd, "-", 1);
        value = -value;
    }
    char digits[24];
    int  count = 0;
    do {
        digits[count++] = char('0' + int(value % 10));
        value /= 10;
    } while (value > 0 && count < int(sizeof(digits)));
    while (count > 0) writeRaw(fd, &digits[--count], 1);
}

void writeHex(int fd, unsigned long long value) {
    static const char* digits = "0123456789abcdef";
    writeStr(fd, "0x");
    char buffer[18];
    int  count = 0;
    do {
        buffer[count++] = digits[value & 0xf];
        value >>= 4;
    } while (value > 0 && count < int(sizeof(buffer)));
    while (count > 0) writeRaw(fd, &buffer[--count], 1);
}

void writeTwoDigits(int fd, int value) {
    static constexpr char digits[] = "0123456789";
    writeRaw(fd, &digits[value / 10], 1);
    writeRaw(fd, &digits[value % 10], 1);
}

void writeMaps(int fd) {
    const int maps = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (maps < 0) return;
    char    buffer[4096];
    ssize_t n = 0;
    while ((n = ::read(maps, buffer, sizeof(buffer))) > 0) writeRaw(fd, buffer, (size_t)n);
    ::close(maps);
}

void crashHandler(int sig, siginfo_t* info, void* context) {
    // 同一时刻多个线程崩溃时只写第一份，其余线程直接按原信号退出。
    if (g_busy) {
        ::signal(sig, SIG_DFL);
        ::raise(sig);
        return;
    }
    g_busy = 1;

    const int fd = ::open(kCrashLog, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd >= 0) {
        struct timespec now {};
        ::clock_gettime(CLOCK_REALTIME, &now);
        struct tm local {};
        ::localtime_r(&now.tv_sec, &local);

        writeStr(fd, "\n=== crash ");
        writeDec(fd, (long long)local.tm_year + 1900);
        writeStr(fd, "-");
        writeTwoDigits(fd, local.tm_mon + 1);
        writeStr(fd, "-");
        writeTwoDigits(fd, local.tm_mday);
        writeStr(fd, " ");
        writeTwoDigits(fd, local.tm_hour);
        writeStr(fd, ":");
        writeTwoDigits(fd, local.tm_min);
        writeStr(fd, ":");
        writeTwoDigits(fd, local.tm_sec);
        writeStr(fd, " pid=");
        writeDec(fd, (long long)::getpid());
        writeStr(fd, " tid=");
        writeDec(fd, (long long)::syscall(SYS_gettid));
        writeStr(fd, " sig=");
        writeDec(fd, sig);
        writeStr(fd, " code=");
        writeDec(fd, info ? info->si_code : -1);
        writeStr(fd, " addr=");
        writeHex(fd, (unsigned long long)(info ? info->si_addr : nullptr));
        writeStr(fd, "\n");

#if defined(__aarch64__)
        if (context) {
            const auto* uc = static_cast<const ucontext_t*>(context);
            writeStr(fd, "pc=");
            writeHex(fd, (unsigned long long)uc->uc_mcontext.pc);
            writeStr(fd, " lr=");
            writeHex(fd, (unsigned long long)uc->uc_mcontext.regs[30]);
            writeStr(fd, " sp=");
            writeHex(fd, (unsigned long long)uc->uc_mcontext.sp);
            writeStr(fd, "\n");
        }
#endif

        void* frames[kMaxFrames];
        const int count = ::backtrace(frames, kMaxFrames);
        writeStr(fd, "--- backtrace ---\n");
        ::backtrace_symbols_fd(frames, count, fd);

        writeStr(fd, "--- /proc/self/maps ---\n");
        writeMaps(fd);
        ::close(fd);
    }

    // 与没有本处理时保持一致：默认动作 + 重新抛出，让守护进程照常看到同一个信号。
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

void install(int sig) {
    struct sigaction action {};
    action.sa_sigaction = crashHandler;
    action.sa_flags     = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&action.sa_mask);
    ::sigaction(sig, &action, nullptr);
}

} // namespace

void installCrashHandler() {
    struct stat info {};
    if (::stat(kCrashLog, &info) == 0 && info.st_size > kMaxBytes) ::truncate(kCrashLog, 0);

    // 预热 libgcc 的回溯（第一次调用要读 unwind 表，不适合放在信号处理里）。
    void* warm[4];
    ::backtrace(warm, 4);

    install(SIGSEGV);
    install(SIGABRT);
    install(SIGBUS);
    install(SIGILL);
    install(SIGFPE);
}

} // namespace mod::helper
