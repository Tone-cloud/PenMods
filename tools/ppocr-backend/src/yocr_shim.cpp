// SPDX-License-Identifier: GPL-3.0-only
/*
 * Copyright (C) 2022-present, PenUniverse.
 * This file is part of the PenMods open source project.
 *
 * Experimental OCR backend: replaces the vendor recognition engine (libyocr.so) with
 * PaddleOCR's PP-OCRv5 mobile recognizer running on ncnn.
 *
 * WHY A SHIM INSTEAD OF A HOOK
 *   The recognition seam is `std::string yocr_recognize(const cv::Mat&)` inside libyocr.so.
 *   Both `cv::Mat` and `std::string` are C++ ABI (libstdc++ 6.0.22 / OpenCV 3.4) while
 *   libPenMods.so is built with libc++ (zig), so hooking that symbol from PenMods would mix
 *   incompatible string layouts. libYoudaoStitch.so only imports six symbols from libyocr.so,
 *   so re-implementing that small surface in the vendor's own toolchain is both simpler and
 *   ABI-safe. See doc/PPOCR_BACKEND_ANALYSIS.md.
 *
 * WHAT IS REPLACED / WHAT IS NOT
 *   Only per-line recognition. Detection and line segmentation (`seg_middle_line`,
 *   `SegLine::*`, the `ydet_ncnn` model) live in libYoudaoStitch.so and are untouched, as is
 *   the 150 MB FST language model (the shipped app never enables it anyway).
 *
 * ABI / RUNTIME PITFALLS THAT COST REAL DEBUGGING TIME (do not re-introduce)
 *   1. OpenCV packs the channel count as `cn - 1`: use `((flags >> 3) & 511) + 1`, not
 *      `(flags >> 3) & 511` -- otherwise every CV_8UC3 Mat is rejected.
 *   2. A Mat may be a non-continuous ROI (no CV_CONTINUOUS_FLAG). Always walk rows with
 *      `step.p[0]`; assuming `cols * cn` overruns the buffer and crashes the whole app.
 *   3. The network has 18385 outputs = blank + 18383 dict characters + ONE extra space
 *      class beyond the dict. Dropping that extra class silently concatenates English
 *      words ("HelloWorld"). Map it to an ASCII space.
 *   4. The app already rescales crops to ~48 px before calling us, so the target height is
 *      a second resample. 48 keeps dense Chinese strokes; 32 is ~2x faster. Runtime knob:
 *      /userdisk/ppocr_target_h.
 *   5. The vendor OCR thread re-recognizes the SAME line as the stitched crop grows (68px ->
 *      138px -> ... -> final). Measured on a real multi-line session: 76 recognitions,
 *      45.9 s total, 27% of the time spent on <300px intermediate crops that are superseded
 *      by a wider crop. /userdisk/ppocr_adaptive_h=<16..48> (absent = off, default) shrinks
 *      only those same-line growing crops <=300px; final crops in that session were all
 *      >=308px, so their quality is untouched. Verify with tools/ppocr-backend/regression
 *      before enabling: it cannot distinguish a genuinely short final line from an
 *      intermediate crop, so it is opt-in only.
 */

#define _GNU_SOURCE 1  // RTLD_DEEPBIND

#include <cstdio>
#include <cstring>
#include <cstdarg>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>
#include <cstdlib>
#include <cmath>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include "net.h"
#include "ppocrv5_dict.h"

#define PPOCR_SHIM_LOG "/userdisk/ppocr_shim.log"

// ---- layout-compatible OpenCV 3.4 cv::Mat ----
namespace cv {
struct MatSize { int* p; };
struct MatStep { size_t* p; size_t buf[2]; };
class Mat {
public:
    int flags;
    int dims;
    int rows, cols;
    unsigned char* data;
    const unsigned char* datastart;
    const unsigned char* dataend;
    const unsigned char* datalimit;
    void* allocator;
    void* u;
    MatSize size;
    MatStep step;
};
} // namespace cv

namespace {

std::mutex g_mtx;
ncnn::Net  g_rec;
bool       g_ready = false;
volatile bool g_interrupt = false;

// ── 自适应高度（实验开关，默认关闭） ─────────────────────────────────────────
// 原厂 OCR 线程会对**同一行**反复识别逐渐变宽的裁切图，最后取最宽的一次。
// 实测（build/diag/scan/report.md）：一次多行扫描 76 次识别、总 45.9 s，
// 其中 27% 花在宽度 <300px 的中间裁切图上（这些结果随后被更宽的裁切取代）。
//
// /userdisk/ppocr_adaptive_h 存在且为 16..48 时启用：当本次裁切图是**同一行的
// 连续变宽**、且宽度 <= 300px（实测最终裁切图都 >=308px）时，用该高度识别中间
// 裁切图；其它情况仍用正常 target_h。默认关闭（文件不存在 = 行为与以前完全一致），
// 因为对「异常短行」无法在线区分中间裁切与最终裁切，必须用样张回归验证。
struct CallState {
    bool      valid = false;
    int       w = 0;
    int       h = 0;
    long long t_ms = 0;
};
CallState g_prev;

long long mono_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int read_int_file(const char* path, int fallback, int lo, int hi) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return fallback;
    char b[16] = {0};
    ssize_t r = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (r <= 0) return fallback;
    int v = atoi(b);
    return (v >= lo && v <= hi) ? v : fallback;
}

void logf(const char* fmt, ...) {
    char buf[1024];
    int n = 0;
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        struct tm tmv;
        localtime_r(&ts.tv_sec, &tmv);
        n += snprintf(buf + n, sizeof(buf) - n, "[%02d:%02d:%02d.%03d] ", tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int)(ts.tv_nsec / 1000000));
    }
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
    va_end(ap);
    if (n < (int)sizeof(buf) - 1) buf[n++] = '\n';
    int fd = open(PPOCR_SHIM_LOG, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) { ssize_t w = write(fd, buf, (size_t)n); (void)w; close(fd); }
}

const char* kParam = "/userdisk/ppocr_models/PP_OCRv5_mobile_rec.ncnn.param";
const char* kBin   = "/userdisk/ppocr_models/PP_OCRv5_mobile_rec.ncnn.bin";

// ── 混合模式：中间帧交给原厂引擎 ─────────────────────────────────────────────
// 原厂 OCR 线程会就同一行反复识别逐渐变宽的裁切图，只取最后（最宽）那次的结果。
// 设备实测（3283 次识别）：这类「同一行继续变宽」的帧占 OCR 总时间的 21%，而原厂
// 2 MB 的 CRNN 比 PP-OCRv5 mobile（8.2 MB）快约 4 倍。于是把**注定被更宽裁切取代**
// 的中间帧（源宽 ≤300px，实测最终帧都 ≥308px）交给原厂引擎，最终帧与宽帧仍走 v5。
// 这样速度上去了，精度关键路径一点没动；任何一步失败都静默回落到 PP-OCRv5。
// 开关：/userdisk/ppocr_hybrid=1 开启（默认关闭，见下方 recognize 里的实测结论）。
const char* kVendorDir = "/oem/YoudaoDictPen/output/aarch64_libs/";
const char* kVendorLib = "/oem/YoudaoDictPen/output/aarch64_libs/libyocr.so";

using VendorRecognize = std::string (*)(const cv::Mat&);
using VendorInit      = bool (*)(std::string, std::string);

void*           g_vendor      = nullptr;
VendorRecognize g_vendorRec   = nullptr;
bool            g_vendorTried = false;

void preload_vendor_deps() {
    // 原厂库 NEEDED libopencv_core/imgproc 3.4 与 libgomp。宿主已经在用这套库，但
    // dlopen 的依赖解析走的是全局搜索路径，所以先按绝对路径全局加载一遍。
    static const char* kDeps[] = {
        "/oem/YoudaoDictPen/output/aarch64_libs/libopencv_core.so.3.4",
        "/oem/YoudaoDictPen/output/aarch64_libs/libopencv_imgproc.so.3.4",
        "/oem/YoudaoDictPen/output/aarch64_libs/libgomp.so.1",
    };
    for (const char* dep : kDeps) {
        if (!dlopen(dep, RTLD_NOW | RTLD_GLOBAL)) logf("hybrid: preload %s failed: %s", dep, dlerror());
    }
}

bool vendor_ready() {
    if (g_vendorTried) return g_vendorRec != nullptr;
    g_vendorTried = true;

    preload_vendor_deps();
    // RTLD_DEEPBIND：让原厂库优先绑定自己的符号，避免和本 shim 的同名导出互相干扰。
    g_vendor = dlopen(kVendorLib, RTLD_NOW | RTLD_LOCAL | RTLD_DEEPBIND);
    if (!g_vendor) {
        logf("hybrid: dlopen(%s) failed: %s", kVendorLib, dlerror());
        return false;
    }
    // 符号名是 Itanium mangling 后的真实导出名（从原厂 .so 的 .dynsym 读出）。
    auto rec  = reinterpret_cast<VendorRecognize>(dlsym(g_vendor, "_Z14yocr_recognizeB5cxx11RKN2cv3MatE"));
    auto init = reinterpret_cast<VendorInit>(dlsym(g_vendor, "_Z23yocr_init_dictpen_modelNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES4_"));
    if (!rec || !init) {
        logf("hybrid: dlsym failed (recognize=%p init=%p)", (void*)rec, (void*)init);
        dlclose(g_vendor);
        g_vendor = nullptr;
        return false;
    }
    // 参数与宿主调用本 shim 时一致（见 yocr_init_dictpen_model 的日志）。
    if (!init(std::string("ocr_model_pro"), std::string("ocr_model"))) {
        logf("hybrid: vendor init failed");
        dlclose(g_vendor);
        g_vendor = nullptr;
        return false;
    }
    g_vendorRec = rec;
    logf("hybrid: vendor engine ready (%s)", kVendorLib);
    return true;
}

bool init_locked() {
    if (g_ready) return true;
    // Thread count is tunable without a rebuild: 1..4 via /userdisk/ppocr_threads.
    // 4 is the historical default; 2-3 leaves cores for UI/camera on 4xA35.
    int threads = read_int_file("/userdisk/ppocr_threads", 4, 1, 4);
    g_rec.opt.num_threads = threads;
    g_rec.opt.use_fp16_packed = false;
    g_rec.opt.use_fp16_storage = false;
    g_rec.opt.use_fp16_arithmetic = false;
    if (g_rec.load_param(kParam) != 0) { logf("init: load_param(%s) FAILED", kParam); return false; }
    if (g_rec.load_model(kBin) != 0)   { logf("init: load_model(%s) FAILED", kBin); return false; }
    g_ready = true;
    logf("init: PP-OCRv5 mobile rec ready (dict=%d, threads=%d)", character_dict_size, threads);
    return true;
}

// ── 后处理：修复英文/数字边界的缺失空格 ─────────────────────────────────────
// h=32 时 CTC 常把窄空格吞掉，日志中常见 about6 metres / 6kilometres / For30years。
// 只插入「前一个字符是字母、后一个是数字」或「数字后跟小写字母」的可疑边界，并排除
// MP3 / 3D / 2nd / x2 / a1 这类正常写法（规则与 regression/test_postprocess.py 同步）。
static bool is_lower_ascii(char c) { return c >= 'a' && c <= 'z'; }
static bool is_upper_ascii(char c) { return c >= 'A' && c <= 'Z'; }
static bool is_alpha_ascii(char c) { return is_lower_ascii(c) || is_upper_ascii(c); }
static bool is_digit_ascii(char c) { return c >= '0' && c <= '9'; }

// 两个字母以内的常见英文功能词：允许 "to1" 这类边界插空格，又不会把 "mp3" 拆开。
static bool is_short_function_word(const std::string& t) {
    static const char* kWords[] = {"to","in","of","at","by","on","or","as","is","it","be","we","he","no","so","my","up","do","go","an","if","me","us"};
    for (size_t i = 0; i < sizeof(kWords) / sizeof(kWords[0]); i++)
        if (t == kWords[i]) return true;
    return false;
}

// 数学记号（sin/cos/log…）紧贴数字时不插空格；以这些前缀开头的小写串同理。
static bool is_math_token(const std::string& t) {
    static const char* kMath[] = {"sin","cos","tan","cot","sec","csc","log","ln","lim","max","min","exp","sinh","cosh","tanh"};
    for (size_t i = 0; i < sizeof(kMath) / sizeof(kMath[0]); i++) {
        const size_t n = strlen(kMath[i]);
        if (t.compare(0, n, kMath[i]) == 0) return true;
    }
    return false;
}

// 是否应在 s[i-1] 与 s[i] 之间插入空格；返回 false 表示保持原样。
static bool need_space_at(const std::string& s, size_t i) {
    if (i == 0 || i >= s.size()) return false;
    const char a = s[i - 1], b = s[i];
    // 字母 -> 数字
    if (is_lower_ascii(a) && is_digit_ascii(b)) {
        size_t start = i;
        while (start > 0 && is_alpha_ascii(s[start - 1])) start--;
        const std::string tok = s.substr(start, i - start);
        if (tok.size() < 2) return false;                 // x2, a1, B2
        int lower = 0, upper = 0;
        for (size_t k = 0; k < tok.size(); k++) {
            if (is_lower_ascii(tok[k])) lower++;
            else if (is_upper_ascii(tok[k])) upper++;
        }
        if (upper == (int)tok.size()) return false;       // COVID19, ARM64
        if (lower < 2) return false;                      // MP3, USB3 (前一段无小写)
        if (tok.size() <= 2) return is_short_function_word(tok);  // to1, in1 vs mp3
        if (is_math_token(tok)) return false;             // sin2, log10
        return true;                                      // about6, year30, For30, iPhone15
    }
    // 数字 -> 小写字母
    if (is_digit_ascii(a) && is_lower_ascii(b)) {
        size_t end = i;
        while (end < s.size() && is_lower_ascii(s[end])) end++;
        const std::string tok = s.substr(i, end - i);
        // 4 个字母以下多为变量/单位/函数名（2sin、2yot、9mm、6km），不插空格。
        if (tok.size() < 4) return false;
        if (is_math_token(tok)) return false;             // 2sinx, 3logx
        if (tok == "st" || tok == "nd" || tok == "rd" || tok == "th") return false;
        return true;                                      // 6kilometres, 30years, paragraph3
    }
    return false;
}

std::string postprocess_spacing(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 4);
    for (size_t i = 0; i < in.size(); i++) {
        if (i > 0 && need_space_at(in, i) && out.back() != ' ') out += ' ';
        out += in[i];
    }
    return out;
}

struct Decoded {
    std::string text;
    float conf = 0.0f;
};

Decoded decode(const ncnn::Mat& out) {
    Decoded r;
    int last = 0;
    double sum = 0.0;
    int cnt = 0;
    for (int i = 0; i < out.h; i++) {
        const float* p = out.row(i);
        int idx = 0; float best = -1e9f;
        for (int j = 0; j < out.w; j++) if (p[j] > best) { best = p[j]; idx = j; }
        if (idx == last) continue;
        last = idx;
        if (idx <= 0) continue;
        sum += (double)best;
        cnt++;
        const int di = idx - 1;
        if (di < character_dict_size) {
            r.text += character_dict[di];
        } else if (!r.text.empty() && r.text.back() != ' ') {
            // PP-OCR appends the space character as one extra class beyond the dict
            // (18385 outputs = blank + 18383 chars + space). Dropping it concatenates
            // English words, so map it to an ASCII space.
            r.text += ' ';
        }
    }
    if (cnt > 0) r.conf = (float)(sum / cnt);
    return r;
}

struct InferResult {
    std::string text;
    float conf = 0.0f;
    int tw = 0;
    int th = 0;
    double ms = 0.0;
};

// Runs the recognizer on the already-packed RGB buffer at a given target height.
InferResult infer_at(const unsigned char* src, int w, int h, int target_h) {
    InferResult r;
    int target_w = (int)((float)w * target_h / h + 0.5f);
    if (target_w < 8) target_w = 8;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    ncnn::Mat in = ncnn::Mat::from_pixels_resize(src, ncnn::Mat::PIXEL_RGB2BGR, w, h, target_w, target_h);
    const float mean[3] = {127.5f, 127.5f, 127.5f};
    const float norm[3] = {1.f / 127.5f, 1.f / 127.5f, 1.f / 127.5f};
    in.substract_mean_normalize(mean, norm);
    ncnn::Extractor ex = g_rec.create_extractor();
    ex.input("in0", in);
    ncnn::Mat out;
    ex.extract("out0", out);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    Decoded d = decode(out);
    r.text = d.text;
    r.conf = d.conf;
    r.tw = target_w;
    r.th = target_h;
    r.ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    return r;
}

static float read_float_file(const char* path, float fallback, float lo, float hi) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return fallback;
    char b[24] = {0};
    ssize_t r = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (r <= 0) return fallback;
    float v = (float)atof(b);
    return (v >= lo && v <= hi) ? v : fallback;
}

} // namespace

__attribute__((constructor)) static void shim_loaded(void) {
    logf("=== libyocr shim (PP-OCRv5/ncnn) loaded, pid=%d ===", (int)getpid());
}

// ---- the 6 symbols libYoudaoStitch.so imports ----
bool yocr_init_dictpen_model(std::string dir, std::string lang) {
    std::lock_guard<std::mutex> lk(g_mtx);
    logf("yocr_init_dictpen_model(dir='%s', lang='%s')", dir.c_str(), lang.c_str());
    (void)dir; (void)lang;
    return init_locked();          // caller inspects w0: must be non-zero on success
}

void yocr_enable_lang_model(std::string a, std::string b) { (void)a; (void)b; }

void yocr_release_dictpen_model() {
    std::lock_guard<std::mutex> lk(g_mtx);
    g_rec.clear();
    g_ready = false;
    logf("yocr_release_dictpen_model()");
}

bool yocr_get_running_interrupt() { return g_interrupt; }

void yocr_set_running_interrupt(bool v) {
    g_interrupt = v;
    logf("yocr_set_running_interrupt(%d)", (int)v);
}

std::string yocr_recognize(const cv::Mat& m) {
    std::lock_guard<std::mutex> lk(g_mtx);
    g_interrupt = false;

    const int type = m.flags & 0xfff;
    const int depth = type & 7;
    const int cn = ((type >> 3) & 0x1ff) + 1;   // OpenCV stores cn-1
    if (!m.data || m.dims != 2 || m.rows <= 0 || m.cols <= 0 || depth != 0 || (cn != 3 && cn != 1)
        || m.rows > 4096 || m.cols > 8192) {
        logf("recognize: unsupported Mat flags=%#x dims=%d rows=%d cols=%d cn=%d data=%p",
             m.flags, m.dims, m.rows, m.cols, cn, (void*)m.data);
        return std::string();
    }
    if (!g_ready && !init_locked()) return std::string();

    const int w = m.cols, h = m.rows;
    // runtime-tunable target height (accuracy/latency tradeoff); 48 = PP-OCRv5's training height
    int target_h = read_int_file("/userdisk/ppocr_target_h", 32, 16, 64);
    int adaptive_h = read_int_file("/userdisk/ppocr_adaptive_h", 0, 0, 48);

    // 判断是否「同一行在继续变宽」：高度基本不变、宽度严格变大、距上次调用 <4 s。
    const long long now = mono_ms();
    const bool same_line = g_prev.valid && h <= g_prev.h + (g_prev.h / 4 + 6) && h >= g_prev.h - (g_prev.h / 4 + 6)
        && w > g_prev.w && (now - g_prev.t_ms) <= 4000;
    // 只有宽度 <=300px 的中间裁切图降档（实测最终裁切图都 >=308px），
    // 并且必须真的在变宽（w/prev_w >= 1.2），避免把短的最终行当成中间帧。
    const bool adaptive_shrink = adaptive_h > 0 && same_line && w <= 300 && g_prev.w >= 40
        && (float)w >= (float)g_prev.w * 1.2f && adaptive_h < target_h;
    if (adaptive_shrink) {
        logf("adaptive: %dx%d (prev %dx%d) -> h=%d (target %d, same line)", w, h, g_prev.w, g_prev.h, adaptive_h, target_h);
        target_h = adaptive_h;
    }

    // 混合模式：同一行正在变宽、且源宽 ≤300px 的中间帧交给原厂引擎。
    // 实测（YDP02X，h=32）收益只有 1-2%：这类帧本来就只有 100-300 ms，原厂引擎自身
    // 也有 150-300 ms 的固定开销（3 帧实测 182/150/315 ms），并不是按模型体积推测的
    // 4 倍。因此默认关闭，仅作实验开关保留：/userdisk/ppocr_hybrid=1 开启。
    const bool intermediate = same_line && w <= 300 && g_prev.w >= 40
        && (float)w >= (float)g_prev.w * 1.2f;
    if (intermediate && read_int_file("/userdisk/ppocr_hybrid", 0, 0, 1) == 1 && vendor_ready()) {
        struct timespec v0, v1;
        clock_gettime(CLOCK_MONOTONIC, &v0);
        std::string text = g_vendorRec(m);
        clock_gettime(CLOCK_MONOTONIC, &v1);
        const double vms = (v1.tv_sec - v0.tv_sec) * 1000.0 + (v1.tv_nsec - v0.tv_nsec) / 1e6;
        logf("recognize[hybrid]: %dx%d cn=%d -> vendor %.1f ms, text=\"%s\"", w, h, cn, vms, text.c_str());
        g_prev.valid = true;
        g_prev.w     = w;
        g_prev.h     = h;
        g_prev.t_ms  = now;
        return text;
    }

    // Always gather into a contiguous buffer using the row stride: the Mat may be a
    // non-continuous ROI (flags without CV_CONTINUOUS_FLAG) and rows would otherwise be
    // read with the wrong stride, overrunning the buffer and taking the app down.
    const size_t stride = (m.step.p && m.step.p[0] > 0) ? (size_t)m.step.p[0] : (size_t)w * cn;
    std::vector<unsigned char> packed((size_t)w * h * 3);
    if (cn == 3) {
        for (int y = 0; y < h; y++) memcpy(&packed[(size_t)y * w * 3], m.data + (size_t)y * stride, (size_t)w * 3);
    } else {
        for (int y = 0; y < h; y++) {
            const unsigned char* row = m.data + (size_t)y * stride;
            unsigned char* dst = &packed[(size_t)y * w * 3];
            for (int x = 0; x < w; x++) { const unsigned char v = row[x]; dst[x * 3] = v; dst[x * 3 + 1] = v; dst[x * 3 + 2] = v; }
        }
    }
    const unsigned char* src = packed.data();

    InferResult best = infer_at(src, w, h, target_h);
    double total_ms = best.ms;

    // 置信度回退（默认关闭，/userdisk/ppocr_fallback=1 开启）：
    // h=32 时遇到低置信度或「字母数字粘连」这类可疑结果，用更高的 fallback_h 重识一次，
    // 取质量更高的一份。中间裁切帧（adaptive/hybrid）不触发，避免拖慢多行扫描。
    const int fallback_on = read_int_file("/userdisk/ppocr_fallback", 0, 0, 1);
    const int fallback_h = read_int_file("/userdisk/ppocr_fallback_h", 48, 16, 64);
    const float conf_threshold = read_float_file("/userdisk/ppocr_conf_threshold", 0.80f, 0.0f, 1.0f);
    const bool fallback_allowed = fallback_on == 1 && !adaptive_shrink && target_h < fallback_h;
    if (fallback_allowed && !best.text.empty()) {
        const bool boundary = postprocess_spacing(best.text) != best.text;
        const bool suspicious = boundary || best.conf < conf_threshold;
        if (suspicious) {
            InferResult alt = infer_at(src, w, h, fallback_h);
            total_ms += alt.ms;
            const bool alt_boundary = postprocess_spacing(alt.text) != alt.text;
            // 质量：粘连扣 0.15 的惩罚，其余比平均置信度；平手时选数值更高者。
            const float score_best = best.conf - (boundary ? 0.15f : 0.0f);
            const float score_alt  = alt.conf - (alt_boundary ? 0.15f : 0.0f);
            const bool use_alt = !alt.text.empty() && score_alt >= score_best;
            logf("recognize[fallback]: %dx%d cn=%d, trigger=%s, orig=(h=%d %dx%d %.1f ms conf=%.3f boundary=%d), alt=(h=%d %dx%d %.1f ms conf=%.3f boundary=%d), use_alt=%d, orig_text=\"%s\", alt_text=\"%s\"",
                 w, h, cn, boundary ? "boundary" : "conf",
                 target_h, best.tw, best.th, best.ms, best.conf, boundary ? 1 : 0,
                 fallback_h, alt.tw, alt.th, alt.ms, alt.conf, alt_boundary ? 1 : 0,
                 use_alt ? 1 : 0, best.text.c_str(), alt.text.c_str());
            if (use_alt) best = alt;
        }
    }

    std::string text = best.text;
    const int postproc_on = read_int_file("/userdisk/ppocr_postproc", 0, 0, 1);
    if (postproc_on == 1 && !text.empty()) {
        const std::string fixed = postprocess_spacing(text);
        if (fixed != text) {
            logf("postfix: \"%s\" -> \"%s\"", text.c_str(), fixed.c_str());
            text = fixed;
        }
    }

    if (adaptive_shrink) {
        logf("recognize[adaptive]: %dx%d cn=%d -> %dx%d, %.1f ms, conf=%.3f, text=\"%s\"", w, h, cn, best.tw, best.th, total_ms, best.conf, text.c_str());
    } else {
        logf("recognize: %dx%d cn=%d -> %dx%d, %.1f ms, conf=%.3f, text=\"%s\"", w, h, cn, best.tw, best.th, total_ms, best.conf, text.c_str());
    }
    g_prev.valid = true;
    g_prev.w = w;
    g_prev.h = h;
    g_prev.t_ms = now;
    return text;
}
