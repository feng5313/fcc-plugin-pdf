// test_pdf_parallel.cpp — (#2971) PDFium 跨文档并发压力 + 文档复用 +
// 免重复渲染断言 + 串行/并行性能数字
// 前置: python gen_test_vector_pdf.py 生成 test_vector.pdf;
//       python gen_test_image_pdf.py 生成 test_image.pdf;
//       python gen_test_layered_pdf.py 生成 test.pdf(P1 28 对象)
// 验证:
//   1) 多线程并行渲染 vs 串行渲染: 结果 hash 逐位一致(跨文档并发稳定性实证,
//      fpdfview.h 官方声明"非线程安全"→ 本测试是并行化的决定性证据)
//   2) 长跑压力(多线程随机任务×大量迭代)无崩溃无死锁
//   3) engine 文档/字节池复用断言: 同 path 多次 Clean 请求 → fileReads==1
//      (磁盘只读一次) 且 docParses <= workerCount
//   4) 磁盘幂等缓存命中 = 零重渲断言(bridge #bs 同请求重发 → pageRenders
//      增量 0; 免重复渲染 #15120)
//   5) 性能数字: 串行 vs 并行 8 层 stratum 总耗时(test.pdf P1 模拟宿主
//      8 层 settle; 数字打印进 stdout 供 report 引用)
//   6) (#2983-R6) stratum Clean doc 池复用 vs 旧 Destructive 逐请求全档解析:
//      hash 逐层等价 + 耗时对照(test.pdf/test3.pdf, 150dpi 编辑口径)
#include "../src/pdf_vector_extract.h"
#include "../src/pdf_vec_internal.h"
#include "../src/pdf_pdfium_engine.h"
#include "../src/pdf_edit_bridge.h"
#include "../src/pdf_fcc_format.h"
#include "../3rd/pdfium/include/fpdf_edit.h"
#include <cstdio>
#include <cstring>
#include <chrono>
#include <atomic>
#include <thread>
#include <mutex>
#include <random>
#include <string>
#include <vector>
#include <filesystem>

using namespace pdfvec;
using namespace pdffcc;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; printf("[FAIL] %s (line %d)\n", msg, __LINE__); } \
} while (0)

// ---------------- 工具 ----------------
static uint64_t hashRgba(const std::vector<uint8_t>& v) {
    uint64_t h = 14695986419422450485ULL;
    if (v.empty()) return h;
    // 全量逐字节(4MB 画布 ~8ms, 测试可承受) — 逐位一致才可信
    for (size_t i = 0; i < v.size(); i++) { h ^= v[i]; h *= 1099511628211ULL; }
    return h;
}

// ---------------- 任务定义 ----------------
struct RenderTask {
    int kind = 0;        // 0=stratum 1=纯背景(看图同源) 2=缩略图
    int page = 0;
    double dpi = 96.0;   // T5 编辑口径用 150(kEditDpi 同源)
    std::vector<int> keep;
};
static bool runTask(const std::string& pdf, const RenderTask& t, std::vector<uint8_t>& rgba) {
    if (t.kind == 0) {
        PageBg bg;
        if (!renderPageStratum(pdf, t.page, t.keep, 0, 0, t.dpi, bg)) return false;
        rgba = std::move(bg.rgba);
        return true;
    }
    if (t.kind == 1) {
        PageBg bg;
        if (!renderPageBackgroundOnly(pdf, t.page, t.dpi, bg, false, nullptr)) return false;
        rgba = std::move(bg.rgba);
        return true;
    }
    int w = 0, h = 0;
    return renderPageThumbnail(pdf, t.page, 128, rgba, w, h);
}

// ---------------- T1: 并行 vs 串行 hash 逐位一致 ----------------
static void testParallelHashConsistency(const std::string& pdf, int nObjs) {
    printf("== T1 并行 vs 串行 hash 一致(%s, %d objs, %d tasks) ==\n",
           pdf.c_str(), nObjs, 8);
    std::vector<RenderTask> tasks;
    // 8 层 stratum(模拟宿主 8 层 settle: 均匀分段 keep 集) + 2 背景 + 2 缩略图
    const int per = std::max(1, nObjs / 8);
    for (int i = 0; i < 8; i++) {
        RenderTask t;
        t.kind = 0;
        t.page = 0;
        for (int j = i * per; j < (i + 1) * per && j < nObjs; j++) t.keep.push_back(j);
        tasks.push_back(t);
    }
    for (int i = 0; i < 2; i++) { RenderTask t; t.kind = 1; t.page = 0; tasks.push_back(t); }
    for (int i = 0; i < 2; i++) { RenderTask t; t.kind = 2; t.page = 0; tasks.push_back(t); }

    // 串行基线(单线程逐任务 — 引擎队列一次一任务在飞=等效串行)
    std::vector<uint64_t> serialHash(tasks.size(), 0);
    std::vector<std::vector<uint8_t>> serialRgba(tasks.size());
    for (size_t i = 0; i < tasks.size(); i++) {
        CHECK(runTask(pdf, tasks[i], serialRgba[i]), "串行渲染任务成功");
        serialHash[i] = hashRgba(serialRgba[i]);
        CHECK(!serialRgba[i].empty() || tasks[i].keep.empty(), "串行产物非空(空keep除外)");
    }

    // 并行(每任务一线程, 全部同时启动)
    const size_t N = tasks.size();
    std::vector<uint64_t> parHash(N, 0);
    std::vector<std::string> parErr(N);
    std::vector<std::thread> ths;
    std::atomic<int> ready{0};
    std::mutex goM;
    std::unique_lock<std::mutex> goLk(goM);
    for (size_t i = 0; i < N; i++) {
        ths.emplace_back([&, i]() {
            std::vector<uint8_t> rgba;
            { std::lock_guard<std::mutex> lk(goM); }
            if (!runTask(pdf, tasks[i], rgba)) parErr[i] = "render-fail";
            parHash[i] = hashRgba(rgba);
            ready.fetch_add(1);
        });
    }
    goLk.unlock();
    for (auto& t : ths) t.join();
    for (size_t i = 0; i < N; i++) {
        CHECK(parErr[i].empty(), "并行渲染任务成功");
        CHECK(parHash[i] == serialHash[i], "并行/串行 hash 逐位一致");
    }
}

// ---------------- T2: 长跑压力(随机任务×迭代) ----------------
static void testLongRunStress(const std::vector<std::string>& pdfs, int nObjs,
                              int threads, int iters) {
    printf("== T2 长跑压力(%d pdf × %d 线程 × %d 迭代) ==\n",
           (int)pdfs.size(), threads, iters);
    std::atomic<int> done{0}, failed{0};
    // 失败分类: fKind[0..2]=stratum/bg/th 渲染失败(keep 越界或引擎竞争)
    std::atomic<int> fKind[3] = {{}, {}, {}};
    std::vector<std::thread> ths;
    for (int t = 0; t < threads; t++) {
        ths.emplace_back([&, t]() {
            std::mt19937 rng(1234 + t);
            for (int it = 0; it < iters; it++) {
                const std::string& pdf = pdfs[rng() % pdfs.size()];
                RenderTask task;
                task.kind = (int)(rng() % 3);
                task.page = 0;
                if (task.kind == 0) {
                    // 随机 keep 集(1..4 个对象序)
                    const int k = 1 + (int)(rng() % 4);
                    for (int i = 0; i < k; i++)
                        task.keep.push_back((int)(rng() % (unsigned)nObjs));
                }
                std::vector<uint8_t> rgba;
                if (!runTask(pdf, task, rgba)) {
                    failed.fetch_add(1);
                    fKind[task.kind].fetch_add(1);
                }
                done.fetch_add(1);
            }
        });
    }
    for (auto& t : ths) t.join();
    const auto st = pdfengine::statSnapshot();
    printf("   done=%d failed=%d (stratum/bg/th=%d/%d/%d, keep越界属正常输入错; "
           "docAcquireFails=%llu)\n",
           done.load(), failed.load(), fKind[0].load(), fKind[1].load(),
           fKind[2].load(), (unsigned long long)st.docAcquireFails);
    pdfengine::statLog("T2-final");
    CHECK(done.load() == threads * iters, "长跑全部任务完成(无崩溃无挂死)");
    // bg/th 任务不依赖 keep → 失败=引擎层问题(doc 竞争/渲染失败), 必须为 0
    CHECK(fKind[1].load() == 0, "长跑 bg 任务零失败(Clean 并发安全)");
    CHECK(fKind[2].load() == 0, "长跑 th 任务零失败(Clean 并发安全)");
}

// ---------------- T3: 文档/字节池复用断言 ----------------
static void testDocReuse(const std::string& pdf) {
    printf("== T3 engine 池复用断言(%s) ==\n", pdf.c_str());
    const auto s0 = pdfengine::statSnapshot();
    // 8 次 Clean 同档请求(缩略图, 不改 doc)
    for (int i = 0; i < 8; i++) {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        CHECK(renderPageThumbnail(pdf, 0, 128, rgba, w, h), "缩略图渲染成功");
    }
    const auto s1 = pdfengine::statSnapshot();
    CHECK(s1.fileReads - s0.fileReads <= 1, "同档 8 请求磁盘全档读至多 1 次(字节池)");
    CHECK(s1.docParses - s0.docParses <= (uint64_t)pdfengine::workerCount(),
          "doc 解析次数 <= worker 数(worker 各自私有实例)");
    CHECK(s1.docReuse + (s1.docParses - s0.docParses) >=
          s0.docReuse + 8 - pdfengine::workerCount(),
          "Clean 请求复用常驻 doc(免每请求全文档解析)");
    printf("   fileReads=%llu docParses=%llu docReuse=%llu workers=%d\n",
           (unsigned long long)(s1.fileReads - s0.fileReads),
           (unsigned long long)(s1.docParses - s0.docParses),
           (unsigned long long)(s1.docReuse - s0.docReuse),
           pdfengine::workerCount());
}

// ---------------- T4: 磁盘幂等缓存命中零重渲断言 ----------------
static void testDiskCacheNoRerender(const std::string& srcPdf) {
    printf("== T4 磁盘幂等缓存命中零重渲(#bs 重发) ==\n");
    // 拷到独立临时目录(缓存目录=该目录/.fcc_cache, 与其他测试隔离)
    std::error_code ec;
    auto tmp = std::filesystem::temp_directory_path(ec) / "fcc_parallel_t4";
    std::filesystem::create_directories(tmp, ec);
    auto pdf = tmp / "t4.pdf";
    std::filesystem::copy_file(srcPdf, pdf, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) { printf("[SKIP] T4: 临时目录拷贝失败\n"); return; }
    const std::string pdfU8 = pdf.u8string();

    const char* tok = "#bs0:1,2,3";
    const char* r1 = pdfbridge::makeEditProject((pdfU8 + tok).c_str());
    CHECK(r1 && *r1, "#bs 首次请求成功");
    const auto s0 = pdfengine::statSnapshot();
    const char* r2 = pdfbridge::makeEditProject((pdfU8 + tok).c_str());
    const auto s1 = pdfengine::statSnapshot();
    CHECK(r2 && *r2, "#bs 重发请求成功");
    CHECK(strcmp(r1, r2) == 0, "#bs 重发返回同一路径(幂等)");
    CHECK(s1.diskCacheHits - s0.diskCacheHits == 1, "重发命中磁盘缓存恰 1 次");
    CHECK(s1.pageRenders - s0.pageRenders == 0, "重发零 PDFium 重渲染(#15120)");
    CHECK(s1.docParses - s0.docParses == 0, "重发零文档重解析");
    printf("   diskHit=%llu pageRenders=%llu docParses=%llu\n",
           (unsigned long long)(s1.diskCacheHits - s0.diskCacheHits),
           (unsigned long long)(s1.pageRenders - s0.pageRenders),
           (unsigned long long)(s1.docParses - s0.docParses));
}

// ---------------- T5: 性能数字(实测定案架构) ----------------
// PDFium 单 worker 串行(跨文档并发不安全实测定案) → 性能来自:
//   ①bytes/doc 池复用(免每请求全档读+全文档解析) — 冷轮 vs 暖轮
//   ②8 层 stratum settle 总时间(报告数字; 旧架构=每层读盘+解析+渲染)
//   ③并发提交正确性(8 线程并发=队列消峰, 结果与串行一致)
static void testPerfSerialVsParallel(const std::string& pdf, int nObjs, double dpi = 96.0) {
    printf("== T5 性能数字: 8 层 stratum + 池复用冷/暖(%.0fdpi, %s) ==\n", dpi, pdf.c_str());
    std::vector<RenderTask> tasks;
    const int per = std::max(1, nObjs / 8);
    for (int i = 0; i < 8; i++) {
        RenderTask t;
        t.kind = 0;
        t.page = 0;
        t.dpi = dpi;
        for (int j = i * per; j < (i + 1) * per && j < nObjs; j++) t.keep.push_back(j);
        tasks.push_back(t);
    }
    using clk = std::chrono::steady_clock;
    const auto c0 = pdfengine::statSnapshot();
    // 首轮(8 层 stratum: bytes 首读 + 解析 1 次 + 逐层页级删渲; #2983-R6 起
    // stratum=DocUse::Clean 池复用, 旧口径"每层重解析"见 T6 对照复现)
    auto t0 = clk::now();
    for (auto& t : tasks) { std::vector<uint8_t> rgba; runTask(pdf, t, rgba); }
    auto t1 = clk::now();
    const double msCold = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const auto c1 = pdfengine::statSnapshot();
    // 并发提交(8 线程同时 → 单 worker 队列逐个执行, PNG/IO 段在调用线程)
    std::vector<std::thread> ths;
    std::vector<std::vector<uint8_t>> out(8);
    std::vector<uint64_t> hashes(8, 0);
    auto t2 = clk::now();
    for (int i = 0; i < 8; i++)
        ths.emplace_back([&, i]() {
            if (runTask(pdf, tasks[i], out[i])) hashes[i] = hashRgba(out[i]);
        });
    for (auto& t : ths) t.join();
    auto t3 = clk::now();
    const double msConcurrent = std::chrono::duration<double, std::milli>(t3 - t2).count();
    const auto c2 = pdfengine::statSnapshot();
    // Clean 池复用: 8 次缩略图(首=doc 解析, 余 7=复用)
    auto t4 = clk::now();
    for (int i = 0; i < 8; i++) {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        renderPageThumbnail(pdf, 0, 128, rgba, w, h);
    }
    auto t5 = clk::now();
    const double msThumb8 = std::chrono::duration<double, std::milli>(t5 - t4).count();
    const auto c3 = pdfengine::statSnapshot();
    printf("   8层stratum(Clean池复用: 解析≤1+逐层页渲): %.1f ms | 8层并发提交(队列): %.1f ms\n"
           "   8缩略图(Clean池: 解析1+复用7): %.1f ms\n"
           "   计数: 首轮 fileReads=%llu docParses=%llu | 并发轮 fileReads+%llu "
           "docParses+%llu | 缩略图轮 docParses+%llu docReuse+%llu\n",
           msCold, msConcurrent, msThumb8,
           (unsigned long long)(c1.fileReads - c0.fileReads),
           (unsigned long long)(c1.docParses - c0.docParses),
           (unsigned long long)(c2.fileReads - c1.fileReads),
           (unsigned long long)(c2.docParses - c1.docParses),
           (unsigned long long)(c3.docParses - c2.docParses),
           (unsigned long long)(c3.docReuse - c2.docReuse));
    // 断言: 并发轮零读盘(bytes 池); 缩略图轮零读盘+至多1次解析+≥7次复用
    CHECK(c2.fileReads - c1.fileReads == 0, "并发 8 层零磁盘读(bytes 池常驻)");
    CHECK(c3.fileReads - c2.fileReads == 0, "8 缩略图零磁盘读(bytes 池常驻)");
    CHECK(c3.docParses - c2.docParses <= 1, "8 缩略图 doc 解析至多 1 次(池复用)");
    CHECK(c3.docReuse - c2.docReuse >= 7, "8 缩略图 doc 复用 ≥7 次(免重复解析)");
    // 并发提交结果与串行一致(逐层 hash: 冷轮已渲染, 此处比对并发轮自身
    // 有效性 — Destructive 每层独立 doc 重解析, 层间无依赖)
    int nonEmpty = 0;
    for (int i = 0; i < 8; i++) if (hashes[i] != 0 && !out[i].empty()) nonEmpty++;
    CHECK(nonEmpty == 8, "并发提交 8 层全部渲染成功");
}

// ---------------- T6: (#2983-R6) stratum Clean 池复用 vs 旧 Destructive 逐请求解析 ----------------
// 旧(#2971): renderPageStratum=DocUse::Destructive → 每请求重新 LoadMemDocument
// (bytes 池命中免磁盘 IO, 全文档解析 CPU 每请求照付; N 层 = N 次全档解析)。
// R6: 删对象不 GenerateContent(内存列表渲染, zorder T4/T5 实证逐像素一致且不污染
// doc) → DocUse::Clean worker 池复用 = N 层共 ≤1 次全档解析。旧成本用逐请求
// Destructive raw stratum(解析+页载入+删补集+GC+渲染)忠实复现对照(同 96/150dpi
// keep 分段), hash 逐层一致 = 渲染等价性双证。
static void testStratumReuseVsDestructive(const std::string& pdf, int nObjs, double dpi) {
    printf("== T6 (#2983-R6) stratum Clean复用 vs 旧Destructive逐请求解析(%.0fdpi, %s) ==\n",
           dpi, pdf.c_str());
    std::vector<std::vector<int>> keeps;
    const int per = std::max(1, nObjs / 8);
    for (int i = 0; i < 8; i++) {
        std::vector<int> k;
        for (int j = i * per; j < (i + 1) * per && j < nObjs; j++) k.push_back(j);
        keeps.push_back(k);
    }
    using clk = std::chrono::steady_clock;

    // 新路径: renderPageStratum(Clean 池复用)
    const auto c0 = pdfengine::statSnapshot();
    auto t0 = clk::now();
    uint64_t hNew = 0;
    bool newOk = true;
    for (auto& k : keeps) {
        PageBg st;
        if (!renderPageStratum(pdf, 0, k, 0, 0, dpi, st)) { newOk = false; break; }
        hNew ^= hashRgba(st.rgba);
    }
    auto t1 = clk::now();
    const double msNew = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const auto c1 = pdfengine::statSnapshot();

    // 旧路径忠实复现: 逐请求 Destructive(LoadMemDocument 重解析 + 删补集 + GC + 渲染)
    const auto c2 = pdfengine::statSnapshot();
    auto t2 = clk::now();
    uint64_t hOld = 0;
    bool oldOk = true;
    for (auto& k : keeps) {
        std::vector<uint8_t> rgba = pdfengine::runWithDoc(
            pdf, pdfengine::DocUse::Destructive, [&](FPDF_DOCUMENT doc) -> std::vector<uint8_t> {
                FPDF_PAGE pg = FPDF_LoadPage(doc, 0);
                if (!pg) return {};
                const int n = FPDFPage_CountObjects(pg);
                std::vector<char> keepHit(n, 0);
                bool valid = true;
                for (int idx : k) {
                    if (idx < 0 || idx >= n) { valid = false; break; }
                    keepHit[idx] = 1;
                }
                std::vector<uint8_t> out;
                if (valid) {
                    std::vector<FPDF_PAGEOBJECT> rm;
                    for (int i = 0; i < n; i++)
                        if (!keepHit[i]) { FPDF_PAGEOBJECT o = FPDFPage_GetObject(pg, i); if (o) rm.push_back(o); }
                    bool ok = true;
                    for (FPDF_PAGEOBJECT o : rm)
                        if (!FPDFPage_RemoveObject(pg, o)) { ok = false; break; }
                    if (ok && FPDFPage_GenerateContent(pg)) {
                        const double wPt = FPDF_GetPageWidth(pg), hPt = FPDF_GetPageHeight(pg);
                        int cw = (int)(wPt * dpi / 72.0 + 0.5), ch = (int)(hPt * dpi / 72.0 + 0.5);
                        if (cw < 1) cw = 1;
                        if (ch < 1) ch = 1;
                        FPDF_BITMAP bmp = FPDFBitmap_Create(cw, ch, 1);
                        if (bmp) {
                            FPDFBitmap_FillRect(bmp, 0, 0, cw, ch, 0x00000000);
                            FPDF_RenderPageBitmap(bmp, pg, 0, 0, cw, ch, 0, 0);
                            const uint8_t* src = (const uint8_t*)FPDFBitmap_GetBuffer(bmp);
                            const int stride = FPDFBitmap_GetStride(bmp);
                            out.resize((size_t)cw * ch * 4);
                            if (src)
                                for (int y = 0; y < ch; y++)
                                    for (int x = 0; x < cw; x++) {   // BGRA→RGBA(bitmapToRgba 同口径)
                                        out[(size_t)y*cw*4 + (size_t)x*4 + 0] = src[(size_t)y*stride + (size_t)x*4 + 2];
                                        out[(size_t)y*cw*4 + (size_t)x*4 + 1] = src[(size_t)y*stride + (size_t)x*4 + 1];
                                        out[(size_t)y*cw*4 + (size_t)x*4 + 2] = src[(size_t)y*stride + (size_t)x*4 + 0];
                                        out[(size_t)y*cw*4 + (size_t)x*4 + 3] = src[(size_t)y*stride + (size_t)x*4 + 3];
                                    }
                            FPDFBitmap_Destroy(bmp);
                        }
                    }
                }
                FPDF_ClosePage(pg);
                return out;
            });
        if (rgba.empty() && !k.empty()) { oldOk = false; break; }
        hOld ^= hashRgba(rgba);
    }
    auto t3 = clk::now();
    const double msOld = std::chrono::duration<double, std::milli>(t3 - t2).count();
    const auto c3 = pdfengine::statSnapshot();
    printf("   新(Clean池复用): %.1f ms (docParses+%llu docReuse+%llu) | "
           "旧(Destructive逐请求复现): %.1f ms (docParses+%llu) | 加速 %.2fx\n",
           msNew, (unsigned long long)(c1.docParses - c0.docParses),
           (unsigned long long)(c1.docReuse - c0.docReuse),
           msOld, (unsigned long long)(c3.docParses - c2.docParses),
           msNew > 0.01 ? msOld / msNew : 0.0);
    CHECK(newOk && oldOk, "T6 两路径 8 层全部渲染成功");
    CHECK(hNew == hOld, "T6 Clean复用 stratum hash == 旧Destructive逐请求(渲染等价)");
    CHECK(c1.docParses - c0.docParses <= 1, "T6 8 层 stratum 全档解析 ≤1 次(Clean 池复用)");
    CHECK(c3.docParses - c2.docParses >= 8, "T6 旧路径复现每请求全档解析(对照有效)");
}

// ---------------- 页对象数(keep 集上界) ----------------
static int countPageObjects(const std::string& pdf, int page) {
    return (int)pdfengine::runWithDoc(pdf, pdfengine::DocUse::Clean,
        [&](FPDF_DOCUMENT doc) -> int {
            FPDF_PAGE pg = FPDF_LoadPage(doc, page);
            if (!pg) return 0;
            const int n = FPDFPage_CountObjects(pg);
            FPDF_ClosePage(pg);
            return n;
        });
}

int main() {
    const std::string vecPdf = "test_vector.pdf";
    const std::string imgPdf = "test_image.pdf";
    const std::string layeredPdf = "test.pdf";
    std::error_code ec;
    const bool hasVec = std::filesystem::exists(vecPdf, ec);
    const bool hasImg = std::filesystem::exists(imgPdf, ec);
    const bool hasLayered = std::filesystem::exists(layeredPdf, ec);
    if (!hasVec) printf("[SKIP] test_vector.pdf 不存在(先 python gen_test_vector_pdf.py)\n");
    if (!hasImg) printf("[SKIP] test_image.pdf 不存在(先 python gen_test_image_pdf.py)\n");
    if (!hasLayered) printf("[SKIP] test.pdf 不存在(先 python gen_test_layered_pdf.py)\n");

    // 先触发一次渲染(懒初始化 worker 池)再查 worker 数
    {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        renderPageThumbnail(hasVec ? "test_vector.pdf" : "test.pdf", 0, 32, rgba, w, h);
    }
    printf("engine workers=%d\n", pdfengine::workerCount());
    CHECK(pdfengine::workerCount() >= 1 && pdfengine::workerCount() <= 4,
          "worker 数 ∈ [1,4]");

    if (hasVec) {
        const int n = countPageObjects(vecPdf, 0);
        CHECK(n > 0, "test_vector.pdf 对象数>0");
        printf("test_vector.pdf P1 objs=%d\n", n);
        testParallelHashConsistency(vecPdf, n);
        testDocReuse(vecPdf);
        testPerfSerialVsParallel(vecPdf, n);
        testDiskCacheNoRerender(vecPdf);
    }
    if (hasImg) {
        const int n = countPageObjects(imgPdf, 0);
        if (n > 0) {
            testParallelHashConsistency(imgPdf, n);
            std::vector<std::string> pdfs{vecPdf, imgPdf};
            if (hasLayered) pdfs.push_back(layeredPdf);
            testLongRunStress(pdfs, std::max(n, 8), 4, 50);
        } else {
            printf("[SKIP] test_image.pdf 无对象\n");
        }
    }
    if (hasLayered) {
        const int n = countPageObjects(layeredPdf, 0);
        CHECK(n > 0, "test.pdf P1 对象数>0");
        printf("test.pdf P1 objs=%d\n", n);
        testPerfSerialVsParallel(layeredPdf, n);
        // 编辑真实口径(bridge kEditDpi=150, 画布 1240x1754) 8 层 settle 数字
        testPerfSerialVsParallel(layeredPdf, n, 150.0);
        // (#2983-R6) Clean 池复用 vs 旧 Destructive 逐请求解析(编辑口径耗时对照)
        testStratumReuseVsDestructive(layeredPdf, n, 150.0);
    }
    // (#2983-R6) test3.pdf(#2983 报告页, 72 页大图 PDF — 全档解析成本真实量级)
    {
        const std::string t3Pdf = "../temp/test3.pdf";
        if (std::filesystem::exists(t3Pdf, ec)) {
            const int n3 = countPageObjects(t3Pdf, 0);
            printf("test3.pdf P1 objs=%d\n", n3);
            if (n3 > 0) testStratumReuseVsDestructive(t3Pdf, n3, 150.0);
        } else {
            printf("[SKIP] ../temp/test3.pdf 不存在(可选性能对照)\n");
        }
    }

    pdfengine::statLog("final");
    printf("\n结果: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
