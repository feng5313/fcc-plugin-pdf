// test_pdf_zorder.cpp — pdfium RemoveObject→reinsert 重排能力验证
// 背景: (#2944) 写回 z 序重建需要「删除页对象后重新插入(句柄存活)」;
// 分层提取的 strata 渲染同样依赖 remove→render→reinsert 往返。
// 用 test_vector.pdf([白底rect][若干path][TEXT]结构)验证:
//   T1 删 TEXT→重插→GenerateContent→save→reload: TEXT 存活
//   T2 全删→逆序重插→save→reload: 对象顺序逆转(z 重排可行)
//   T3 path 坐标 save 往返稳定(量化 hash 幂等的前提)
#include "../src/pdf_vector_extract.h"
#include <cstdio>
#include <cstring>
#include <cmath>
#include <vector>
#include <string>
#include <filesystem>
#include <algorithm>
#define NOMINMAX
#include "fpdfview.h"
#include "fpdf_edit.h"
#include "fpdf_save.h"
#ifdef _WIN32
#include <windows.h>
#endif

using namespace pdfvec;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; printf("[FAIL] %s (line %d)\n", msg, __LINE__); } \
} while (0)

// ---- 最小 SaveAsCopy 写文件 ----
struct FW { FPDF_FILEWRITE fw; FILE* f; bool ok = true; };
static int writeBlock(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
    FW* w = (FW*)self;
    if (!w->f || (size > 0 && fwrite(data, 1, size, w->f) != size)) { w->ok = false; return 0; }
    return 1;
}
static bool saveDoc(FPDF_DOCUMENT doc, const std::string& path) {
    FILE* f = nullptr;
#ifdef _WIN32
    std::wstring wp;
    wp.resize((size_t)MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0) - 1);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wp.data(), (int)wp.size() + 1);
    f = _wfopen(wp.c_str(), L"wb");
#else
    f = fopen(path.c_str(), "wb");
#endif
    if (!f) return false;
    FW w;
    memset(&w, 0, sizeof w);
    w.fw.version = 1;
    w.fw.WriteBlock = writeBlock;
    w.f = f;
    w.ok = true;   // memset 后默认成员初始化器不生效 — 必须显式复位
    bool ret = FPDF_SaveAsCopy(doc, &w.fw, 0) != 0;
    long sz = ftell(f);
    fclose(f);
    return ret && w.ok;
}
static std::vector<uint8_t> readBytes(const std::string& p) {
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return {};
    std::vector<uint8_t> b; char buf[65536]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) b.insert(b.end(), buf, buf + n);
    fclose(f);
    return b;
}
static FPDF_DOCUMENT loadDoc(const std::vector<uint8_t>& b) {
    return FPDF_LoadMemDocument(b.data(), (int)b.size(), nullptr);
}
// 对象类型序列(内容流序)
static std::vector<int> objTypes(FPDF_PAGE pg) {
    std::vector<int> v;
    int n = FPDFPage_CountObjects(pg);
    for (int i = 0; i < n; i++) {
        FPDF_PAGEOBJECT o = FPDFPage_GetObject(pg, i);
        v.push_back(o ? FPDFPageObj_GetType(o) : -1);
    }
    return v;
}
// path 首对象全部点坐标(量化到 1e-3)
static std::vector<double> pathPointsQuant(FPDF_PAGEOBJECT o) {
    std::vector<double> v;
    int n = FPDFPath_CountSegments(o);
    for (int i = 0; i < n; i++) {
        FPDF_PATHSEGMENT s = FPDFPath_GetPathSegment(o, i);
        if (!s) continue;
        float x, y;
        if (FPDFPathSegment_GetPoint(s, &x, &y)) {
            v.push_back(std::round(x * 1000.0) / 1000.0);
            v.push_back(std::round(y * 1000.0) / 1000.0);
        }
    }
    return v;
}

// (#2983-R6) 页渲染 FNV-1a hash(96dpi 透明底 BGRA 逐字节): 无 GC 渲染能力
// 验证的度量口径 — 与 parallel 测试 hashRgba 同算法
static uint64_t renderPageHash(FPDF_PAGE pg) {
    const double wPt = FPDF_GetPageWidth(pg);
    const double hPt = FPDF_GetPageHeight(pg);
    int w = (int)(wPt * 96.0 / 72.0 + 0.5), h = (int)(hPt * 96.0 / 72.0 + 0.5);
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    FPDF_BITMAP bmp = FPDFBitmap_Create(w, h, 1);   // BGRA(stratum 同口径)
    uint64_t hh = 14695986419422450485ULL;
    if (bmp) {
        FPDFBitmap_FillRect(bmp, 0, 0, w, h, 0x00000000);
        FPDF_RenderPageBitmap(bmp, pg, 0, 0, w, h, 0, 0);
        const uint8_t* p = (const uint8_t*)FPDFBitmap_GetBuffer(bmp);
        const int stride = FPDFBitmap_GetStride(bmp);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w * 4; x++) {
                hh ^= p[(size_t)y * stride + x];
                hh *= 1099511628211ULL;
            }
        FPDFBitmap_Destroy(bmp);
    }
    return hh;
}

int main() {
    printf("=== pdf_zorder API 单测 ===\n");
    std::filesystem::path tmp = std::filesystem::temp_directory_path() / "fcc_zorder";
    std::filesystem::remove_all(tmp);
    std::filesystem::create_directories(tmp);
    std::string pdf = (tmp / "z.pdf").string();
    {
        std::error_code ec;
        std::filesystem::copy_file("test_vector.pdf", pdf, ec);
        if (ec) { printf("[SKIP] test_vector.pdf 缺失\n"); return 2; }
    }
    // (#2971) pdfvecLock 已废(engine 并行引擎); 测试单线程直调 PDFium 无需锁
    ensurePdfiumInit();

    auto bytes = readBytes(pdf);
    CHECK(!bytes.empty(), "read pdf");
    FPDF_DOCUMENT doc = loadDoc(bytes);
    CHECK(doc != nullptr, "load doc");
    FPDF_PAGE pg = FPDF_LoadPage(doc, 0);
    CHECK(pg != nullptr, "load page 0");

    // 基线: 类型序列 [PATH(白底), PATH..., FORM, TEXT] — TEXT 在最后
    auto types0 = objTypes(pg);
    printf("  [info] 基线对象数=%zu 序列=", types0.size());
    for (int t : types0) printf("%d ", t);
    printf("\n");
    CHECK(types0.size() >= 8, "object count");
    CHECK(types0.back() == FPDF_PAGEOBJ_TEXT, "TEXT is last (fixture 语义)");

    // ---- T1: 删 TEXT → 重插 → save → reload 存活 ----
    {
        FPDF_PAGEOBJECT text = FPDFPage_GetObject(pg, (int)types0.size() - 1);
        CHECK(text != nullptr, "text obj handle");
        CHECK(FPDFPage_RemoveObject(pg, text), "remove TEXT");
        CHECK((int)objTypes(pg).size() == (int)types0.size() - 1, "count after remove");
        CHECK(FPDFPage_InsertObject(pg, text), "reinsert TEXT");
        CHECK(FPDFPage_GenerateContent(pg), "generate content");
        std::string p1 = (tmp / "t1.pdf").string();
        CHECK(saveDoc(doc, p1), "save t1");
        FPDF_ClosePage(pg);
        FPDF_CloseDocument(doc);
        auto b1 = readBytes(p1);
        FPDF_DOCUMENT d1 = loadDoc(b1);
        CHECK(d1 != nullptr, "reload t1");
        FPDF_PAGE pg1 = FPDF_LoadPage(d1, 0);
        CHECK(pg1 != nullptr, "reload page");
        auto t1 = objTypes(pg1);
        CHECK(std::find(t1.begin(), t1.end(), FPDF_PAGEOBJ_TEXT) != t1.end(),
              "T1: reinserted TEXT survives save/reload");
        // T3: path 坐标往返(取首个 PATH)
        FPDF_PAGEOBJECT p0a = FPDFPage_GetObject(pg1, 0);
        auto q1 = pathPointsQuant(p0a);
        FPDF_ClosePage(pg1);
        FPDF_CloseDocument(d1);
        // 原始 pdf 的同对象坐标
        FPDF_DOCUMENT d0 = loadDoc(bytes);
        FPDF_PAGE pg0b = FPDF_LoadPage(d0, 0);
        FPDF_PAGEOBJECT p0b = FPDFPage_GetObject(pg0b, 0);
        auto q0 = pathPointsQuant(p0b);
        FPDF_ClosePage(pg0b);
        FPDF_CloseDocument(d0);
        CHECK(q0 == q1, "T3: path coords stable across save roundtrip (quant 1e-3)");
        printf("  [info] T1+T3 done (pts=%zu)\n", q0.size());
        // 继续用重载后的 doc
        doc = loadDoc(b1);
        pg = FPDF_LoadPage(doc, 0);
    }

    // ---- T2: 全删 → 逆序重插 → save → reload 顺序逆转 ----
    {
        auto before = objTypes(pg);
        int n = (int)before.size();
        std::vector<FPDF_PAGEOBJECT> objs;
        for (int i = 0; i < n; i++) objs.push_back(FPDFPage_GetObject(pg, i));
        for (FPDF_PAGEOBJECT o : objs) CHECK(FPDFPage_RemoveObject(pg, o), "remove all");
        CHECK(objTypes(pg).empty(), "page emptied");
        std::reverse(objs.begin(), objs.end());
        for (FPDF_PAGEOBJECT o : objs) CHECK(FPDFPage_InsertObject(pg, o), "reinsert rev");
        CHECK(FPDFPage_GenerateContent(pg), "generate content rev");
        std::string p2 = (tmp / "t2.pdf").string();
        CHECK(saveDoc(doc, p2), "save t2");
        FPDF_ClosePage(pg);
        FPDF_CloseDocument(doc);
        auto b2 = readBytes(p2);
        FPDF_DOCUMENT d2 = loadDoc(b2);
        CHECK(d2 != nullptr, "reload t2");
        FPDF_PAGE pg2 = FPDF_LoadPage(d2, 0);
        auto after = objTypes(pg2);
        CHECK(after.size() == before.size(), "T2: count preserved");
        // 期望: 顺序完全逆转(TEXT 首位, 白底 PATH 末位)
        std::vector<int> expect = before;
        std::reverse(expect.begin(), expect.end());
        CHECK(after == expect, "T2: full z-order reversal persisted");
        printf("  [info] T2 after 序列=");
        for (int t : after) printf("%d ", t);
        printf("\n");
        FPDF_ClosePage(pg2);
        FPDF_CloseDocument(d2);
    }

    // ---- T4: RemoveObject 后不 GenerateContent 直接渲染(stratum Clean 化前提) ----
    // (#2983-R6) 前提验证: PDFium 渲染走页对象内存列表(非重解析内容流) →
    // 删除后无需 GenerateContent 即可渲染出删除效果; 与 GC 路径逐像素一致
    {
        FPDF_DOCUMENT d4 = loadDoc(bytes);
        FPDF_PAGE pg4 = d4 ? FPDF_LoadPage(d4, 0) : nullptr;
        CHECK(pg4 != nullptr, "T4 load page");
        const int n4 = (int)objTypes(pg4).size();
        const uint64_t hFull = renderPageHash(pg4);
        FPDF_PAGEOBJECT text = FPDFPage_GetObject(pg4, n4 - 1);
        CHECK(text != nullptr, "T4 text obj handle");
        CHECK(FPDFPage_RemoveObject(pg4, text), "T4 remove TEXT");
        const uint64_t hNoGc = renderPageHash(pg4);   // 无 GenerateContent 渲染
        FPDF_ClosePage(pg4);
        FPDF_CloseDocument(d4);
        FPDF_DOCUMENT d5 = loadDoc(bytes);            // 对照: GC 路径
        FPDF_PAGE pg5 = d5 ? FPDF_LoadPage(d5, 0) : nullptr;
        CHECK(pg5 != nullptr, "T4 load page (gc path)");
        FPDF_PAGEOBJECT text2 = FPDFPage_GetObject(pg5, n4 - 1);
        CHECK(text2 != nullptr, "T4 text handle (gc path)");
        CHECK(FPDFPage_RemoveObject(pg5, text2), "T4 remove TEXT (gc path)");
        CHECK(FPDFPage_GenerateContent(pg5), "T4 generate content");
        const uint64_t hGc = renderPageHash(pg5);
        FPDF_ClosePage(pg5);
        FPDF_CloseDocument(d5);
        CHECK(hNoGc != hFull, "T4: 删除生效(渲染已变化, 非重解析内容流)");
        CHECK(hNoGc == hGc, "T4: 无GC渲染 == GC渲染(逐像素hash一致)");
        printf("  [info] T4 hFull=%llx hNoGc=%llx hGc=%llx\n",
               (unsigned long long)hFull, (unsigned long long)hNoGc,
               (unsigned long long)hGc);
    }

    // ---- T5: 同 doc 多 keep 集逐次删渲(doc 池 Clean 复用前提) ----
    // (#2983-R6) 前提验证: 页内存态删除+ClosePage 不污染 doc — 重 LoadPage
    // 对象集恢复; SaveAsCopy 不持久化未 GC 的删除; 同 doc 逐次不同删除集
    // 渲染互不干扰(engine Clean 池复用 stratum 的正确性基础)
    {
        FPDF_DOCUMENT d6 = loadDoc(bytes);
        FPDF_PAGE pg6 = d6 ? FPDF_LoadPage(d6, 0) : nullptr;
        CHECK(pg6 != nullptr, "T5 load page");
        const int n5 = (int)objTypes(pg6).size();
        const uint64_t hFull0 = renderPageHash(pg6);
        FPDF_ClosePage(pg6);
        // stratum 式 #1: 删前半对象 → 渲染 → 关页(无 GC; 先收集句柄再删,
        // 边删边取会因列表左移取错对象 — 与 renderPageStratum 同口径)
        const int half = n5 / 2;
        uint64_t hS1 = 0, hS2 = 0;
        {
            FPDF_PAGE pg = FPDF_LoadPage(d6, 0);
            std::vector<FPDF_PAGEOBJECT> rm;
            for (int i = 0; i < half; i++) rm.push_back(FPDFPage_GetObject(pg, i));
            for (FPDF_PAGEOBJECT o : rm) FPDFPage_RemoveObject(pg, o);
            hS1 = renderPageHash(pg);
            FPDF_ClosePage(pg);
        }
        // 重载页: 对象数恢复 + 全页渲染不变(doc 未被内存态删除污染)
        {
            FPDF_PAGE pg = FPDF_LoadPage(d6, 0);
            CHECK((int)objTypes(pg).size() == n5, "T5: 重载页对象集恢复(doc 无页字典污染)");
            CHECK(renderPageHash(pg) == hFull0, "T5: 重载页渲染 == 原始全页(池复用安全)");
            FPDF_ClosePage(pg);
        }
        // stratum 式 #2: 删后半对象 → 渲染(与 #1 互不干扰; 同口径先收集)
        {
            FPDF_PAGE pg = FPDF_LoadPage(d6, 0);
            std::vector<FPDF_PAGEOBJECT> rm;
            for (int i = half; i < n5; i++) rm.push_back(FPDFPage_GetObject(pg, i));
            for (FPDF_PAGEOBJECT o : rm) FPDFPage_RemoveObject(pg, o);
            hS2 = renderPageHash(pg);
            FPDF_ClosePage(pg);
        }
        CHECK(hS1 != hS2 && hS1 != hFull0 && hS2 != hFull0,
              "T5: 两个 keep 集渲染互异且均非全页");
        // 保存完整性: 未 GC 的删除不持久化(SaveAsCopy 后内容 == 原始)
        {
            std::string p6 = (tmp / "t5.pdf").string();
            CHECK(saveDoc(d6, p6), "T5 save doc");
            auto b6 = readBytes(p6);
            FPDF_DOCUMENT d7 = loadDoc(b6);
            FPDF_PAGE pg7 = d7 ? FPDF_LoadPage(d7, 0) : nullptr;
            CHECK(pg7 != nullptr, "T5 reload saved");
            CHECK((int)objTypes(pg7).size() == n5, "T5: 保存重载对象数不变(删除未持久化)");
            CHECK(renderPageHash(pg7) == hFull0, "T5: 保存重载渲染 == 原始全页");
            FPDF_ClosePage(pg7);
            FPDF_CloseDocument(d7);
        }
        FPDF_CloseDocument(d6);
        printf("  [info] T5 hFull=%llx hS1=%llx hS2=%llx\n",
               (unsigned long long)hFull0, (unsigned long long)hS1,
               (unsigned long long)hS2);
    }

    printf("=== 结果: pass=%d fail=%d ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
