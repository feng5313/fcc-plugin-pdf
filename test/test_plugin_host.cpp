// ============================================================================
// fcc_pdf_plugin 独立单元测试 — 直接 LoadLibrary 插件验证解码功能
// 不依赖 fcc.exe 宿主 (规避启动时序), stub FccHostApi 提供最小回调表。
// 验证: 插件导出/init/register_format/decode_image/extract_page/
//       page_count/create_thumbnail + 渲染像素正确性 (白底/黑边框/页码)
// 用法: fcc_pdf_test.exe [pdf路径] [插件dll路径]
// ============================================================================
#include "../api/fcc_plugin_api.h"

#include <windows.h>
#include <psapi.h>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <cstring>
#include <string>
#include <chrono>

// ---------- stub host API ----------
static bool s_formatRegistered = false;

// 翻页测试桩: 记录 keybind 回调与 override 推送
static void (*s_keybindCb)(const char*, void*) = nullptr;
static void* s_keybindUserdata = nullptr;
static const char* s_curFilePath = nullptr;   // 模拟宿主当前文件
static uint8_t* s_overridePix = nullptr;      // override 推送副本
static int s_overrideW = 0, s_overrideH = 0;
static int s_clearCount = 0;

static bool stub_register_format(const char* ext, int category) {
    printf("[stub] register_format(%s, cat=%d)\n", ext, category);
    if (ext && 0 == strcmp(ext, ".pdf") && category == 3) s_formatRegistered = true;
    return true;
}
static void stub_log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("[stub log] ");
    vprintf(fmt, ap);
    va_end(ap);
}
static void stub_keybind_register_action(const char*, const char*, const char*,
                                          void (*cb)(const char*, void*), void* ud) {
    s_keybindCb = cb;
    s_keybindUserdata = ud;
}
static void stub_keybind_register_binding(const char*, int, int, int, const char*) {}
static void stub_ui_register_draw(void (*)(void*), void*) {}
static void stub_add_translation(const char*, const char*, const char*) {}
static void stub_viewer_get_screen_size(int* w, int* h) { *w = 3840; *h = 2160; }
static const char* stub_get_current_file_path() { return s_curFilePath; }
static bool stub_set_display_override(const uint8_t* rgba, int w, int h) {
    free(s_overridePix);
    s_overridePix = (uint8_t*)malloc((size_t)w * h * 4);
    memcpy(s_overridePix, rgba, (size_t)w * h * 4);
    s_overrideW = w;
    s_overrideH = h;
    return true;
}
static void stub_clear_display_override() { ++s_clearCount; }
// (#2933 导航事件) init 会注册: 提供空桩(测试不驱动导航路径)
static void stub_input_register(bool (*)(int, int, int, int, int, void*), void*) {}

static FccHostApi makeStubHost() {
    FccHostApi h = {};
    h.version = FCC_PLUGIN_API_VERSION;
    h.register_format = stub_register_format;
    h.log = stub_log;
    h.keybind_register_action = stub_keybind_register_action;
    h.keybind_register_binding = stub_keybind_register_binding;
    h.ui_register_draw = stub_ui_register_draw;
    h.add_translation = stub_add_translation;
    h.viewer_get_screen_size = stub_viewer_get_screen_size;
    h.get_current_file_path = stub_get_current_file_path;
    h.set_display_override = stub_set_display_override;
    h.clear_display_override = stub_clear_display_override;
    h.input_register = stub_input_register;   // init 注册导航回调(空桩)
    return h;
}

// ---------- 像素辅助 ----------
static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

// 统计区域平均亮度 (0-255)
static double regionMean(const uint8_t* rgba, int w, int h, int x0, int y0, int x1, int y1) {
    x0 = clampi(x0, 0, w - 1); y0 = clampi(y0, 0, h - 1);
    x1 = clampi(x1, 1, w); y1 = clampi(y1, 1, h);
    double sum = 0;
    long n = 0;
    for (int y = y0; y < y1; y += 3) {
        for (int x = x0; x < x1; x += 3) {
            const uint8_t* p = rgba + ((size_t)y * w + x) * 4;
            sum += 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2];
            ++n;
        }
    }
    return n ? sum / n : -1.0;
}

// 行上是否存在暗像素 (找黑色边框)
static bool rowHasDark(const uint8_t* rgba, int w, int y, int x0, int x1) {
    for (int x = x0; x < x1; ++x) {
        const uint8_t* p = rgba + ((size_t)y * w + x) * 4;
        if (p[0] < 100 && p[1] < 100 && p[2] < 100) return true;
    }
 return false;
}

// (#2983-R11) 区域内暗像素计数 — 降档渲染后笔画像素占比低, 均值阈值不适配
// (#d600 档笔画~8% 区域面积 → 均值~238, 但暗核心像素仍稳定存在)
static long regionDarkCount(const uint8_t* rgba, int w, int h,
                            int x0, int y0, int x1, int y1) {
    x0 = clampi(x0, 0, w - 1); y0 = clampi(y0, 0, h - 1);
    x1 = clampi(x1, 1, w); y1 = clampi(y1, 1, h);
    long n = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            const uint8_t* p = rgba + ((size_t)y * w + x) * 4;
            if (p[0] < 100 && p[1] < 100 && p[2] < 100) ++n;
        }
    return n;
}

// ---------- main ----------
int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);   // 崩溃时输出不丢失(定位用)
    const char* pdfPath = argc > 1 ? argv[1] : "test_multipage.pdf";
    const char* dllPath = argc > 2
        ? argv[2]
        : "D:\\work\\fcc\\build\\Release\\plugins\\fcc_pdf_plugin.dll";

    printf("== fcc_pdf_plugin 单元测试 ==\nPDF: %s\nDLL: %s\n\n", pdfPath, dllPath);

    // (#2929) 系统级集成 kill-switch: 单元测试进程不是 fcc.exe, 禁止真实写注册表
    // (否则会把测试进程路径写进 fcc.pdf 关联)。真实链路由 fcc.exe --log --exit-sec 5
    // 实测验证。
    _putenv("FCC_PDF_SYSREG_DISABLE=1");
    printf("[stub] FCC_PDF_SYSREG_DISABLE=1 (system integration skipped in test)\n\n");

    HMODULE dll = nullptr;
    {
        // 插件依赖 pdfium.dll 与其同目录: 先把该目录加入搜索路径
        std::string dir(dllPath);
        size_t slash = dir.find_last_of("\\/");
        if (slash != std::string::npos) {
            dir.resize(slash);
            SetDllDirectoryA(dir.c_str());
        }
        dll = LoadLibraryA(dllPath);
    }
    if (!dll) {
        printf("FAIL: LoadLibrary 错误 %lu\n", GetLastError());
        return 1;
    }
    auto getApi = (const FccPluginApi* (*)())GetProcAddress(dll, "fcc_plugin_get_api");
    if (!getApi) {
        printf("FAIL: 无导出 fcc_plugin_get_api\n");
        FreeLibrary(dll);
        return 1;
    }
    const FccPluginApi* api = getApi();
    if (!api || api->category != FCC_CAT_FILE_FORMAT || !api->init || !api->funcs) {
        printf("FAIL: api 结构异常 (name=%s)\n", api ? api->name : "(null)");
        FreeLibrary(dll);
        return 1;
    }
    printf("[OK] 导出: name=%s version=%u\n", api->name, api->version);

    FccHostApi host = makeStubHost();
    if (!api->init(&host)) {
        printf("FAIL: init 返回 false\n");
        FreeLibrary(dll);
        return 1;
    }
    if (!s_formatRegistered) {
        printf("FAIL: init 未注册 .pdf (cat=3)\n");
        api->shutdown();
        FreeLibrary(dll);
        return 1;
    }
    printf("[OK] init + register_format(.pdf, cat=3)\n");

    const FccFileFormatPluginFuncs* ff = (const FccFileFormatPluginFuncs*)api->funcs;
    int failed = 0;

    // ---- can_handle ----
    if (!ff->can_handle || !ff->can_handle(".pdf") || (ff->can_handle && ff->can_handle(".jpg"))) {
        printf("FAIL: can_handle\n");
        ++failed;
    } else {
        printf("[OK] can_handle(.pdf)=true / can_handle(.jpg)=false\n");
    }

    // ---- page_count: 5 ----
    int pages = ff->page_count ? ff->page_count(pdfPath) : 0;
    if (pages != 5) {
        printf("FAIL: page_count=%d (期望 5)\n", pages);
        ++failed;
    } else {
        printf("[OK] page_count = 5\n");
    }

    // ---- decode_image: 首页 150DPI → A4 595x842pt → 1240x1754 ----
    uint8_t* px = nullptr;
    int w = 0, h = 0, ow = 0, oh = 0;
    if (!ff->decode_image || !ff->decode_image(pdfPath, &px, &w, &h, &ow, &oh) || !px) {
        printf("FAIL: decode_image\n");
        ++failed;
    } else {
        printf("[OK] decode_image: %dx%d (orig %dx%d)\n", w, h, ow, oh);
        if (w != 1240 || h != 1754) {
            printf("FAIL: 尺寸 %dx%d 期望 1240x1754 (A4@150DPI)\n", w, h);
            ++failed;
        } else {
            // 像素验证: 白底 / 黑色边框(20pt=42px处) / 中央大数字
            double centerMean = regionMean(px, w, h, w / 2 - 100, h / 2 - 100, w / 2 + 100, h / 2 + 100);
            double bgMean = regionMean(px, w, h, 120, 120, w - 120, 300);
            bool hasBorder = rowHasDark(px, w, 90, 30, w - 30);
            printf("     中心亮度=%.0f 背景=%.0f 边框=%s\n", centerMean, bgMean, hasBorder ? "有" : "无");
            if (bgMean < 240) { printf("FAIL: 背景非白 (%.0f)\n", bgMean); ++failed; }
            if (centerMean > 200) { printf("FAIL: 中心无页码笔画 (%.0f)\n", centerMean); ++failed; }
            if (!hasBorder) { printf("FAIL: 未检出黑边框\n"); ++failed; }
            if (ow != w || oh != h) { printf("FAIL: orig 尺寸不一致\n"); ++failed; }
        }
        ff->free_pixels(px);
    }

    // ---- extract_page(3): 第4页中央大数字4 ----
    if (!ff->extract_page) {
        printf("FAIL: extract_page 缺失\n");
        ++failed;
    } else {
        uint8_t* p2 = nullptr;
        int w2 = 0, h2 = 0;
        if (!ff->extract_page(pdfPath, 3, &p2, &w2, &h2) || !p2) {
            printf("FAIL: extract_page(3)\n");
            ++failed;
        } else {
            double c = regionMean(p2, w2, h2, w2 / 2 - 100, h2 / 2 - 100, w2 / 2 + 100, h2 / 2 + 100);
            printf("[OK] extract_page(3): %dx%d 中心亮度=%.0f\n", w2, h2, c);
            if (c > 200) { printf("FAIL: 第4页中心无笔画\n"); ++failed; }
            ff->free_pixels(p2);
        }
        // 越界页应失败
        uint8_t* bad = (uint8_t*)0x1;
        int bw = 0, bh = 0;
        if (ff->extract_page(pdfPath, 99, &bad, &bw, &bh)) {
            printf("FAIL: 越界页 99 未报错\n");
            ++failed;
        } else {
            printf("[OK] 越界页 99 正确失败\n");
        }
    }

    // ---- create_thumbnail(maxDim=256): A4 纵向 → 181x256 ----
    if (!ff->create_thumbnail) {
        printf("FAIL: create_thumbnail 缺失\n");
        ++failed;
    } else {
        uint8_t* t = nullptr;
        int tw = 0, th = 0;
        if (!ff->create_thumbnail(pdfPath, &t, &tw, &th, 256) || !t) {
            printf("FAIL: create_thumbnail\n");
            ++failed;
        } else {
            printf("[OK] create_thumbnail(256): %dx%d\n", tw, th);
            if (th != 256 || tw != 181) {
                printf("FAIL: 缩略图尺寸 %dx%d 期望 181x256\n", tw, th);
                ++failed;
            }
            double bg = regionMean(t, tw, th, 20, 20, tw - 20, 60);
            if (bg < 240) { printf("FAIL: 缩略图背景非白 (%.0f)\n", bg); ++failed; }
            ff->free_pixels(t);
        }
    }

    // ---- get_metadata ----
    if (!ff->get_metadata) {
        printf("FAIL: get_metadata 缺失\n");
        ++failed;
    } else {
        char buf[512] = {};
        if (!ff->get_metadata(pdfPath, buf, sizeof(buf))) {
            printf("FAIL: get_metadata 返回 false\n");
            ++failed;
        } else {
            printf("[OK] get_metadata: %s\n", buf);
            if (!strstr(buf, "\"pages\":5")) { printf("FAIL: metadata 页数\n"); ++failed; }
        }
    }

    // ---- 页键语义 (#2965 缩略图快路径): 无页键 == "#p0"(首页), "#p1" 必不同 ----
    if (ff->create_thumbnail) {
        uint8_t* a = nullptr; uint8_t* b = nullptr; uint8_t* c = nullptr;
        int aw = 0, ah = 0, bw = 0, bh = 0, cw = 0, ch = 0;
        const std::string key0 = std::string(pdfPath) + "#p0";
        const std::string key1 = std::string(pdfPath) + "#p1";
        const bool okA = ff->create_thumbnail(pdfPath, &a, &aw, &ah, 256);
        const bool okB = ff->create_thumbnail(key0.c_str(), &b, &bw, &bh, 256);
        const bool okC = ff->create_thumbnail(key1.c_str(), &c, &cw, &ch, 256);
        if (!okA || !okB || !okC) {
            printf("FAIL: create_thumbnail 页键调用失败\n"); ++failed;
        } else if (aw != bw || ah != bh ||
                   memcmp(a, b, (size_t)aw * ah * 4) != 0) {
            printf("FAIL: 无页键缩略图与 #p0 不一致 (默认出图非首页)\n"); ++failed;
        } else {
            printf("[OK] create_thumbnail 无页键 == #p0 (%dx%d 逐像素一致)\n", aw, ah);
        }
        if (okA && okC && aw == cw && ah == ch &&
            memcmp(a, c, (size_t)aw * ah * 4) == 0) {
            printf("FAIL: #p0 与 #p1 缩略图逐像素相同 (未按目标页渲染)\n"); ++failed;
        } else if (okC) {
            printf("[OK] #p1 缩略图与首页不同 (%dx%d)\n", cw, ch);
        }
        ff->free_pixels(a); ff->free_pixels(b); ff->free_pixels(c);
    }

    // ---- 尺度钳制 (#2962 新口径 maxDim≤2048): 输出不得超过 150DPI 等效尺寸 ----
    if (ff->create_thumbnail && ff->decode_image) {
        uint8_t* t = nullptr; int tw = 0, th = 0;
        uint8_t* d = nullptr; int dw = 0, dh = 0, ow = 0, oh = 0;
        if (!ff->create_thumbnail(pdfPath, &t, &tw, &th, 2048) || !t) {
            printf("FAIL: create_thumbnail(2048)\n"); ++failed;
        } else if (!ff->decode_image(pdfPath, &d, &dw, &dh, &ow, &oh) || !d) {
            printf("FAIL: decode_image 参照失败\n"); ++failed;
        } else if (tw > dw || th > dh) {
            printf("FAIL: 缩略图 %dx%d 超过 150DPI 等效 %dx%d (放大做无用功)\n",
                   tw, th, dw, dh);
            ++failed;
        } else {
            printf("[OK] create_thumbnail(2048)=%dx%d ≤ 150DPI 等效 %dx%d (钳制生效)\n",
                   tw, th, dw, dh);
        }
        ff->free_pixels(t); ff->free_pixels(d);
    }

    // ---- (#2983-R11) #dM 分辨率档: decode_image/extract_page path 含 "#dM" 段 →
    //      按长边=M 像素目标档光栅化(矢量重光栅化, 放大保清晰); 无段=默认150DPI
    //      (向后兼容)。A4 595x842pt: #d600→424x600, #d3508(=2x150DPI)→2480x3508 ----
    if (ff->decode_image) {
        // 1) 低档 #d600: 尺寸按比例 + orig=渲染尺寸 + 内容有效(笔画/白底)
        uint8_t* p600 = nullptr;
        int w6 = 0, h6 = 0, ow6 = 0, oh6 = 0;
        const std::string key600 = std::string(pdfPath) + "#d600";
        if (!ff->decode_image(key600.c_str(), &p600, &w6, &h6, &ow6, &oh6) || !p600) {
            printf("FAIL: decode_image(#d600)\n"); ++failed;
        } else {
            printf("[OK] decode_image(#d600): %dx%d (orig %dx%d)\n", w6, h6, ow6, oh6);
            if (h6 != 600 || abs(w6 - 424) > 2) {
                printf("FAIL: #d600 尺寸 %dx%d 期望 424x600 (A4 长边=600 等比)\n", w6, h6);
                ++failed;
            }
            if (ow6 != w6 || oh6 != h6) {
                printf("FAIL: #d600 orig 尺寸不一致\n"); ++failed;
            }
            double centerM = regionMean(p600, w6, h6, w6 / 2 - 80, h6 / 2 - 80,
                                        w6 / 2 + 80, h6 / 2 + 80);
            double bgM = regionMean(p600, w6, h6, 60, 60, w6 - 60, 150);
            long darkC = regionDarkCount(p600, w6, h6, w6 / 2 - 80, h6 / 2 - 80,
                                         w6 / 2 + 80, h6 / 2 + 80);
            printf("     中心亮度=%.0f 背景=%.0f 中心暗像素=%ld\n", centerM, bgM, darkC);
            if (bgM < 240) { printf("FAIL: #d600 背景非白 (%.0f)\n", bgM); ++failed; }
            if (darkC < 50) { printf("FAIL: #d600 中心无笔画核心 (暗像素=%ld)\n", darkC); ++failed; }
            ff->free_pixels(p600);
        }
        // 2) 高档 #d3508 (2x150DPI): 尺寸按比例放大=重光栅化非拉伸(2x 边长)
        uint8_t* p35 = nullptr;
        int w35 = 0, h35 = 0, ow35 = 0, oh35 = 0;
        const std::string key3508 = std::string(pdfPath) + "#d3508";
        if (!ff->decode_image(key3508.c_str(), &p35, &w35, &h35, &ow35, &oh35) || !p35) {
            printf("FAIL: decode_image(#d3508)\n"); ++failed;
        } else {
            printf("[OK] decode_image(#d3508): %dx%d (orig %dx%d)\n", w35, h35, ow35, oh35);
            if (h35 != 3508 || abs(w35 - 2480) > 4) {
                printf("FAIL: #d3508 尺寸 %dx%d 期望 2480x3508 (2x 150DPI 档)\n", w35, h35);
                ++failed;
            }
            long dark35 = regionDarkCount(p35, w35, h35, w35 / 2 - 400, h35 / 2 - 400,
                                          w35 / 2 + 400, h35 / 2 + 400);
            printf("     中心暗像素=%ld\n", dark35);
            if (dark35 < 500) { printf("FAIL: #d3508 中心无笔画核心 (暗像素=%ld)\n", dark35); ++failed; }
            ff->free_pixels(p35);
        }
        // 3) 页键+分辨率档叠加: "#p2#d600" → 第3页长边600
        uint8_t* pp = nullptr;
        int wp = 0, hp = 0, owp = 0, ohp = 0;
        const std::string keyP2 = std::string(pdfPath) + "#p2#d600";
        if (!ff->decode_image(keyP2.c_str(), &pp, &wp, &hp, &owp, &ohp) || !pp) {
            printf("FAIL: decode_image(#p2#d600)\n"); ++failed;
        } else {
            // 第3页中心应为大数字3(笔画)
            long c = regionDarkCount(pp, wp, hp, wp / 2 - 80, hp / 2 - 80,
                                     wp / 2 + 80, hp / 2 + 80);
            printf("[OK] decode_image(#p2#d600): %dx%d 中心暗像素=%ld\n", wp, hp, c);
            if (hp != 600 || abs(wp - 424) > 2) {
                printf("FAIL: #p2#d600 尺寸 %dx%d 期望 424x600\n", wp, hp);
                ++failed;
            }
            if (c < 50) { printf("FAIL: #p2#d600 第3页中心无笔画核心\n"); ++failed; }
            ff->free_pixels(pp);
        }
        // 4) extract_page 带 #dM 档: 页号参数优先, path 剥后缀
        if (ff->extract_page) {
            uint8_t* ep = nullptr;
            int ew = 0, eh = 0;
            const std::string keyE = std::string(pdfPath) + "#d600";
            if (!ff->extract_page(keyE.c_str(), 3, &ep, &ew, &eh) || !ep) {
                printf("FAIL: extract_page(#d600, 3)\n"); ++failed;
            } else {
                long c = regionDarkCount(ep, ew, eh, ew / 2 - 80, eh / 2 - 80,
                                         ew / 2 + 80, eh / 2 + 80);
                printf("[OK] extract_page(#d600, 3): %dx%d 中心暗像素=%ld\n", ew, eh, c);
                if (eh != 600 || abs(ew - 424) > 2) {
                    printf("FAIL: extract_page #d600 尺寸 %dx%d 期望 424x600\n", ew, eh);
                    ++failed;
                }
                if (c < 50) { printf("FAIL: extract_page #d600 第4页中心无笔画核心\n"); ++failed; }
                ff->free_pixels(ep);
            }
        }
        // 5) #d0 无效档 → 默认 150DPI 行为(向后兼容)
        {
            uint8_t* pd = nullptr;
            int wdd = 0, hdd = 0, owd = 0, ohd = 0;
            const std::string keyD0 = std::string(pdfPath) + "#d0";
            if (!ff->decode_image(keyD0.c_str(), &pd, &wdd, &hdd, &owd, &ohd) || !pd) {
                printf("FAIL: decode_image(#d0)\n"); ++failed;
            } else {
                if (wdd != 1240 || hdd != 1754) {
                    printf("FAIL: #d0 应回落默认档 1240x1754, 实得 %dx%d\n", wdd, hdd);
                    ++failed;
                } else {
                    printf("[OK] decode_image(#d0) = 默认 150DPI 档 1240x1754\n");
                }
                ff->free_pixels(pd);
            }
        }
        // 6) create_thumbnail 的 #dM 被忽略: maxDim 参数钳制优先(缩略图语义不变)
        if (ff->create_thumbnail) {
            uint8_t* t = nullptr;
            int tw = 0, th = 0;
            const std::string keyT = std::string(pdfPath) + "#p1#d3000";
            if (!ff->create_thumbnail(keyT.c_str(), &t, &tw, &th, 256) || !t) {
                printf("FAIL: create_thumbnail(#d3000, 256)\n"); ++failed;
            } else {
                if (th > 256 || tw > 256) {
                    printf("FAIL: create_thumbnail 输出 %dx%d 超过 maxDim=256 (#dM 应被忽略)\n",
                           tw, th);
                    ++failed;
                } else {
                    printf("[OK] create_thumbnail(#p1#d3000, 256)=%dx%d (maxDim 参数优先)\n",
                           tw, th);
                }
                ff->free_pixels(t);
            }
        }
    }

    // ---- 耗时基准 (#2965 轻量化验收: 改动前后对比数据) ----
    {
        using clk = std::chrono::steady_clock;
        auto msOf = [](clk::time_point t0) {
            return std::chrono::duration<double, std::milli>(clk::now() - t0).count();
        };
        double pcBest = 1e9, thBest = 1e9, dcBest = 1e9;
        auto keepMin = [](double& best, double v) { if (v < best) best = v; };
        for (int i = 0; i < 5; ++i) {
            auto t0 = clk::now();
            if (ff->page_count) ff->page_count(pdfPath);
            keepMin(pcBest, msOf(t0));
        }
        for (int i = 0; i < 3; ++i) {
            uint8_t* t = nullptr; int tw = 0, th = 0;
            auto t0 = clk::now();
            const bool ok = ff->create_thumbnail &&
                            ff->create_thumbnail(pdfPath, &t, &tw, &th, 256);
            const double dt = msOf(t0);
            if (ok && t) ff->free_pixels(t);
            keepMin(thBest, dt);
        }
        for (int i = 0; i < 3; ++i) {
            uint8_t* p = nullptr; int w = 0, h = 0, ow = 0, oh = 0;
            auto t0 = clk::now();
            const bool ok = ff->decode_image &&
                            ff->decode_image(pdfPath, &p, &w, &h, &ow, &oh);
            const double dt = msOf(t0);
            if (ok && p) ff->free_pixels(p);
            keepMin(dcBest, dt);
        }
        printf("[bench] page_count=%.1fms  create_thumbnail(256)=%.1fms  "
               "decode_image(150DPI)=%.1fms\n", pcBest, thBest, dcBest);
    }

    // ---- 翻页管线: update(文件感知) → keybind(翻页渲染) → override 推送 ----
    // (#2941 翻页渲染异步化: 任务投递后台线程) → 每步后轮询 update 收割推送
    auto pump = [&](int ms) {
        for (int t = 0; t < ms; t += 5) {
            api->update(0.016f);
            Sleep(5);
        }
    };
    if (!s_keybindCb) {
        printf("FAIL: keybind 未注册回调\n");
        ++failed;
    } else {
        // 模拟宿主打开 PDF: update 感知当前文件 → 插件加载页数
        s_curFilePath = pdfPath;
        if (!api->update) {
            printf("FAIL: update 回调缺失\n");
            ++failed;
        } else {
            api->update(0.0);
            // PageDown x2 → 第3页 (0-based 2); 中心应为数字3笔画
            s_keybindCb("pdf_next_page", s_keybindUserdata);
            s_keybindCb("pdf_next_page", s_keybindUserdata);
            pump(2000);   // 异步渲染线程收割
            if (!s_overridePix) {
                printf("FAIL: 翻页未推送 override 像素\n");
                ++failed;
            } else {
                double c = regionMean(s_overridePix, s_overrideW, s_overrideH,
                                      s_overrideW / 2 - 100, s_overrideH / 2 - 100,
                                      s_overrideW / 2 + 100, s_overrideH / 2 + 100);
                printf("[OK] 翻页x2 → override %dx%d 中心亮度=%.0f (期望<200 有笔画)\n",
                       s_overrideW, s_overrideH, c);
                if (c > 200) { printf("FAIL: 第3页中心无笔画\n"); ++failed; }
                // PageUp → 第2页
                s_keybindCb("pdf_prev_page", s_keybindUserdata);
                pump(2000);
                double c2 = regionMean(s_overridePix, s_overrideW, s_overrideH,
                                       s_overrideW / 2 - 100, s_overrideH / 2 - 100,
                                       s_overrideW / 2 + 100, s_overrideH / 2 + 100);
                printf("[OK] 翻页-1 → 中心亮度=%.0f\n", c2);
                if (c2 > 200) { printf("FAIL: 第2页中心无笔画\n"); ++failed; }
                // 首页再按 PageUp 应忽略 (越界)
                int clearBefore = s_clearCount;
                s_keybindCb("pdf_prev_page", s_keybindUserdata);
                s_keybindCb("pdf_prev_page", s_keybindUserdata);
                if (s_clearCount != clearBefore) {
                    printf("FAIL: 首页越界翻页不应触发 clear (clear=%d→%d)\n",
                           clearBefore, s_clearCount);
                    ++failed;
                } else {
                    printf("[OK] 首页越界翻页被忽略\n");
                }
            }
            // 模拟切换到非 PDF 文件 → update 应清除 override
            int clearBefore2 = s_clearCount;
            s_curFilePath = "D:\\other\\photo.jpg";
            api->update(1.0);
            pump(2000);
            if (s_clearCount == clearBefore2) {
                printf("FAIL: 切换文件未清除 override\n");
                ++failed;
            } else {
                printf("[OK] 切换到非 PDF → override 已清除 (clear=%d)\n", s_clearCount);
            }
            s_curFilePath = nullptr;
        }
    }
    free(s_overridePix);
    s_overridePix = nullptr;

    // ---- 峰值工作集 (#2965 惰性加载验收: 整档读入内存 vs 按需分块读) ----
    {
        auto k32GetMem = (BOOL (WINAPI*)(HANDLE, PROCESS_MEMORY_COUNTERS*, DWORD))
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "K32GetProcessMemoryInfo");
        PROCESS_MEMORY_COUNTERS pmc = {};
        pmc.cb = sizeof(pmc);
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        const double fileMb = GetFileAttributesExA(pdfPath, GetFileExInfoStandard, &fa)
            ? ((double)fa.nFileSizeHigh * 4294967296.0 + (double)fa.nFileSizeLow) / 1048576.0
            : -1.0;
        if (k32GetMem && k32GetMem(GetCurrentProcess(), &pmc, sizeof(pmc)))
            printf("[mem] peak_working_set=%.1fMB (pdf=%.1fMB)\n",
                   pmc.PeakWorkingSetSize / 1048576.0, fileMb);
    }

    // ---- shutdown ----
    if (api->shutdown) api->shutdown();
    printf("\n== 结果: %s (失败 %d 项) ==\n", failed ? "FAIL" : "ALL PASS", failed);
    FreeLibrary(dll);
    return failed ? 1 : 0;
}
