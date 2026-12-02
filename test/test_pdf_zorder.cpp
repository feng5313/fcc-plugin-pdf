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

    printf("=== 结果: pass=%d fail=%d ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
