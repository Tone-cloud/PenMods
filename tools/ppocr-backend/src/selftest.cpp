// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tiny on-device harness for the experimental PP-OCR shim.
 *
 * Links against libyocr.so built by scripts/build.sh, feeds PPM (P6) / PGM (P5)
 * line crops through yocr_recognize() and prints the returned text and wall time.
 * It exists so shim changes can be validated on the pen without scanning paper:
 *
 *   LD_LIBRARY_PATH=/userdisk/ppocr_selftest:/oem/YoudaoDictPen/output/aarch64_libs \
 *       ./ppocr_selftest crop1.ppm crop2.ppm ...
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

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

bool yocr_init_dictpen_model(std::string dir, std::string lang);
std::string yocr_recognize(const cv::Mat& m);

static double mono_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

// Reads a binary PGM/PPM. Header: magic, w, h, maxval, then a single whitespace byte.
static bool read_pnm(const char* path, int& w, int& h, int& cn, std::vector<unsigned char>& pixels) {
    FILE* f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path); return false; }
    char magic[3] = {0};
    if (fscanf(f, "%2s", magic) != 1 || (strcmp(magic, "P5") != 0 && strcmp(magic, "P6") != 0)) {
        fprintf(stderr, "%s: not P5/P6\n", path);
        fclose(f);
        return false;
    }
    cn = (strcmp(magic, "P6") == 0) ? 3 : 1;
    int nums[3] = {0, 0, 0};
    for (int i = 0; i < 3; i++) {
        int c;
        do {
            c = fgetc(f);
            if (c == EOF) { fclose(f); return false; }
            if (c == '#') { while ((c = fgetc(f)) != EOF && c != '\n') {} }
        } while (c <= ' ');
        ungetc(c, f);
        if (fscanf(f, "%d", &nums[i]) != 1) { fclose(f); return false; }
    }
    w = nums[0];
    h = nums[1];
    if (w <= 0 || h <= 0 || w > 8192 || h > 4096) {
        fprintf(stderr, "%s: bad size %dx%d\n", path, w, h);
        fclose(f);
        return false;
    }
    int sep = fgetc(f); // the single whitespace byte after maxval
    (void)sep;
    pixels.resize((size_t)w * h * cn);
    size_t got = fread(pixels.data(), 1, pixels.size(), f);
    fclose(f);
    if (got != pixels.size()) {
        fprintf(stderr, "%s: short read %zu/%zu\n", path, got, pixels.size());
        return false;
    }
    return true;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s crop.ppm|crop.pgm ...\n", argv[0]);
        return 2;
    }
    if (!yocr_init_dictpen_model("ocr_model_pro", "ocr_model")) {
        fprintf(stderr, "yocr_init_dictpen_model failed\n");
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        int w = 0, h = 0, cn = 0;
        std::vector<unsigned char> pixels;
        if (!read_pnm(argv[i], w, h, cn, pixels)) continue;
        int sz[2] = {h, w};
        cv::Mat m;
        memset(&m, 0, sizeof(m));
        m.flags = 0x42FF0000 | ((cn - 1) << 3);   // CV_8U, channels cn
        m.dims = 2;
        m.rows = h;
        m.cols = w;
        m.data = pixels.data();
        m.datastart = pixels.data();
        m.dataend = pixels.data() + pixels.size();
        m.datalimit = m.dataend;
        m.size.p = sz;
        m.step.p = m.step.buf;
        m.step.buf[0] = (size_t)w * cn;
        m.step.buf[1] = (size_t)cn;
        double t0 = mono_ms();
        std::string text = yocr_recognize(m);
        double ms = mono_ms() - t0;
        printf("%s\t%dx%d\t%.0f ms\t%s\n", argv[i], w, h, ms, text.c_str());
        fflush(stdout);
    }
    return 0;
}
