// pdf_text_extract.cpp — (#2947) PDFium 文本提取实现
// ⚠️ 对象句柄存活期纪律: FPDFText_GetTextObject 返回句柄在 FPDFText_ClosePage
//   之后悬垂(实测随机 AV) — 全部对象侧 API 在 tp 存活期内完成。
#include "pdf_text_extract.h"
#include "pdf_vector_extract.h"
#include "fpdf_text.h"
#include "fpdf_edit.h"
#include <cmath>
#include <map>
#include <mutex>

namespace pdftxt {

// ---------------------------------------------------------------- 签名
static uint64_t fnv(uint64_t h, const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < len; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}
static uint64_t fnvI(uint64_t h, long long v) { return fnv(h, &v, sizeof v); }
static uint64_t fnvF(uint64_t h, float v) {   // ×1e4 量化取整
    long long q = (long long)((double)v * 10000.0 + (v >= 0 ? 0.5 : -0.5));
    return fnvI(h, q);
}

uint64_t runQuantHash(const ExtractedRun& r) {
    uint64_t h = 14695986419422450485ULL;
    h = fnvI(h, r.renderMode);
    h = fnvF(h, r.fontSizePt);
    h = fnv(h, r.fill, 4);
    h = fnv(h, r.stroke, 4);
    h = fnvF(h, r.strokeWidth);
    h = fnvF(h, r.angleRad);
    h = fnvI(h, r.weight);
    h = fnvI(h, r.italic ? 1 : 0); h = fnvI(h, r.bold ? 1 : 0);
    { // baseFontName
        h = fnvI(h, (long long)r.baseFontName.size());
        h = fnv(h, r.baseFontName.data(), r.baseFontName.size());
    }
    h = fnvI(h, (long long)r.cps.size());
    for (uint32_t cp : r.cps) h = fnvI(h, cp);
    for (size_t i = 0; i < r.ox.size(); i++) { h = fnvF(h, r.ox[i]); h = fnvF(h, r.oy[i]); }
    // objIndex/包围盒 不参与(派生量; 写回侧由内容匹配)
    return h;
}

// ---------------------------------------------------------------- UTF-8
std::string cpsToUtf8(const std::vector<uint32_t>& cps) {
    std::string s;
    s.reserve(cps.size() * 2);
    for (uint32_t cp : cps) {
        if (cp == 0) continue;
        if (cp < 0x80) s += (char)cp;
        else if (cp < 0x800) { s += (char)(0xC0 | (cp >> 6)); s += (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            if (cp >= 0xD800 && cp < 0xE000) continue;   // 孤代理(过滤)
            s += (char)(0xE0 | (cp >> 12)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F));
        } else { s += (char)(0xF0 | (cp >> 18)); s += (char)(0x80 | ((cp >> 12) & 0x3F)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F)); }
    }
    return s;
}

// ---------------------------------------------------------------- 单页提取
// 顶层 TEXT 对象 ptr→z 序索引表; 提取字符流按对象分组(FORM 内文字跳过留背景)
static void extractRuns(FPDF_PAGE page, FPDF_TEXTPAGE tp, PageText& out, TextExtractStats* st) {
    std::map<FPDF_PAGEOBJECT, int> topIdx;
    {
        int nObj = FPDFPage_CountObjects(page);
        for (int i = 0; i < nObj; i++) {
            FPDF_PAGEOBJECT o = FPDFPage_GetObject(page, i);
            if (o && FPDFPageObj_GetType(o) == FPDF_PAGEOBJ_TEXT) topIdx[o] = i;
        }
    }
    std::map<FPDF_PAGEOBJECT, int> runOf;
    std::vector<ExtractedRun> runs;
    int n = FPDFText_CountChars(tp);
    for (int i = 0; i < n; i++) {
        if (FPDFText_IsGenerated(tp, i)) { if (st) st->generatedSkipped++; continue; }
        FPDF_PAGEOBJECT o = FPDFText_GetTextObject(tp, i);
        if (!o) continue;
        auto ti = topIdx.find(o);
        if (ti == topIdx.end()) { if (st) st->runsInFormSkipped++; continue; }   // FORM 内
        int ri;
        auto rr = runOf.find(o);
        if (rr == runOf.end()) {
            ri = (int)runs.size();
            runOf[o] = ri;
            runs.push_back(ExtractedRun{});
            ExtractedRun& r = runs.back();
            r.objIndex = ti->second;
            r.liveObj = FPDFPage_GetObject(page, ti->second);   // 删除用指针(先集后删)
            // run 首字符: 对象级样式快照(字体/字号/颜色/描边/渲染模式)
            r.fontSizePt = (float)FPDFText_GetFontSize(tp, i);
            unsigned R = 0, G = 0, B = 0, A = 0;
            if (FPDFText_GetFillColor(tp, i, &R, &G, &B, &A)) {
                r.fill[0] = (uint8_t)R; r.fill[1] = (uint8_t)G; r.fill[2] = (uint8_t)B; r.fill[3] = (uint8_t)A;
            }
            if (FPDFText_GetStrokeColor(tp, i, &R, &G, &B, &A)) {
                r.stroke[0] = (uint8_t)R; r.stroke[1] = (uint8_t)G; r.stroke[2] = (uint8_t)B; r.stroke[3] = (uint8_t)A;
            }
            r.angleRad = FPDFText_GetCharAngle(tp, i);
            r.weight = FPDFText_GetFontWeight(tp, i);
            if (r.weight <= 0) r.weight = 400;
            char name[256] = {}; int flags = 0;
            if (FPDFText_GetFontInfo(tp, i, name, sizeof name, &flags) > 0) r.baseFontName = name;
            FPDF_FONT f = FPDFTextObj_GetFont(o);
            if (f) {
                char fam[256] = {};
                if (FPDFFont_GetFamilyName(f, fam, sizeof fam) > 0) r.familyName = fam;
                int w = FPDFFont_GetWeight(f);
                if (w > 0) r.weight = w;
            }
            r.renderMode = (int)FPDFTextObj_GetTextRenderMode(o);
            if (r.renderMode < 0) r.renderMode = 0;
            float sw = 0.f;
            FPDFPageObj_GetStrokeWidth(o, &sw);
            r.strokeWidth = sw;
            // 字形启发: 名称/字重
            std::string ln = r.baseFontName;
            for (auto& c : ln) c = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
            r.italic = ln.find("italic") != std::string::npos || ln.find("oblique") != std::string::npos;
            r.bold = ln.find("bold") != std::string::npos || r.weight >= 600;
        } else {
            ri = rr->second;
        }
        ExtractedRun& r = runs[ri];
        double l = 0, rr_ = 0, bb = 0, tt = 0;
        if (!FPDFText_GetCharBox(tp, i, &l, &rr_, &bb, &tt)) continue;
        double x = 0, y = 0;
        FPDFText_GetCharOrigin(tp, i, &x, &y);
        r.cps.push_back(FPDFText_GetUnicode(tp, i));
        r.ox.push_back((float)x);
        r.oy.push_back((float)y);
        if (r.cps.size() == 1) { r.l = l; r.r = rr_; r.b = bb; r.t = tt; }
        else {
            if (l < r.l) r.l = l;
            if (rr_ > r.r) r.r = rr_;
            if (bb < r.b) r.b = bb;
            if (tt > r.t) r.t = tt;
        }
    }
    for (auto& r : runs) {
        if (r.cps.empty()) continue;   // 空对象不产出
        r.hash = runQuantHash(r);
        if (st) { st->runsCaptured++; st->charsCaptured += (int)r.cps.size(); }
        out.runs.push_back(std::move(r));
    }
}

// ---------------------------------------------------------------- 载入与页级提取
// 文档载入同 #2944 惯例: 全量读文件字节 → FPDF_LoadMemDocument(规避路径编码差异)
static bool readFileBytes(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = nullptr;
#ifdef _WIN32
    std::wstring w;
    for (size_t i = 0; i < path.size();) {   // UTF-8 → UTF-16
        unsigned c = (unsigned char)path[i];
        uint32_t cp = c; size_t adv = 1;
        if (c >= 0xF0 && i + 3 < path.size()) { cp = ((c & 7) << 18) | ((path[i+1] & 63) << 12) | ((path[i+2] & 63) << 6) | (path[i+3] & 63); adv = 4; }
        else if (c >= 0xE0 && i + 2 < path.size()) { cp = ((c & 15) << 12) | ((path[i+1] & 63) << 6) | (path[i+2] & 63); adv = 3; }
        else if (c >= 0xC0 && i + 1 < path.size()) { cp = ((c & 31) << 6) | (path[i+1] & 63); adv = 2; }
        i += adv;
        if (cp >= 0x10000) { w += (wchar_t)(0xD800 + ((cp - 0x10000) >> 10)); w += (wchar_t)(0xDC00 + ((cp - 0x10000) & 0x3FF)); }
        else w += (wchar_t)cp;
    }
    f = _wfopen(w.c_str(), L"rb");
#else
    f = fopen(path.c_str(), "rb");
#endif
    if (!f) return false;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return false; }
    out.resize((size_t)n);
    size_t rd = fread(out.data(), 1, (size_t)n, f);
    fclose(f);
    return rd == (size_t)n;
}

// ⚠️ FPDF_LoadMemDocument **不拷贝**缓冲(悬垂=静默崩溃) — 字节须与 doc 同生命周期
struct OwnedDoc {
    FPDF_DOCUMENT doc = nullptr;
    std::vector<uint8_t> bytes;
};

static bool loadDoc(const std::string& pdfPath, OwnedDoc& od) {
    pdfvec::ensurePdfiumInit();
    if (!readFileBytes(pdfPath, od.bytes)) return false;
    od.doc = FPDF_LoadMemDocument(od.bytes.data(), (int)od.bytes.size(), nullptr);
    return od.doc != nullptr;
}
// 载入→提取→严格逆序释放(tp 先于 page 先于 doc); 全程持 pdfium 锁
static bool extractOne(FPDF_DOCUMENT doc, int page, PageText& out, TextExtractStats* st) {
    FPDF_PAGE pg = FPDF_LoadPage(doc, page);
    if (!pg) { if (st) st->pagesFailed++; return false; }
    out.page = page;
    out.wPt = FPDF_GetPageWidth(pg);
    out.hPt = FPDF_GetPageHeight(pg);
    FPDF_TEXTPAGE tp = FPDFText_LoadPage(pg);
    bool ok = false;
    if (tp) {
        extractRuns(pg, tp, out, st);
        ok = !out.runs.empty();
        FPDFText_ClosePage(tp);   // ⚠️ 之后对象句柄全部失效
    }
    FPDF_ClosePage(pg);
    if (ok && st) st->pagesOk++;
    return ok;
}

bool extractPageTexts(const std::string& pdfPath, int page, PageText& out, TextExtractStats* st) {
    std::lock_guard<std::mutex> lk(*pdfvec::pdfvecLock());
    OwnedDoc od;
    if (!loadDoc(pdfPath, od)) return false;
    bool ok = extractOne(od.doc, page, out, st);
    FPDF_CloseDocument(od.doc);   // 先关 doc(内部引用字节), 再释放 od.bytes(析构)
    return ok;
}

// 已载入页直接提取(写回侧新基线重提; 不加锁 — 调用方(objects 模式)已持锁)
bool extractLoadedPageText(FPDF_PAGE page, FPDF_TEXTPAGE tp, PageText& out, TextExtractStats* st) {
    if (!page || !tp) return false;
    out.page = -1;   // 页号由调用方上下文可知
    out.wPt = FPDF_GetPageWidth(page);
    out.hPt = FPDF_GetPageHeight(page);
    extractRuns(page, tp, out, st);
    return true;
}

bool extractAllPagesTexts(const std::string& pdfPath, std::vector<PageText>& out, TextExtractStats* st) {
    std::lock_guard<std::mutex> lk(*pdfvec::pdfvecLock());
    OwnedDoc od;
    if (!loadDoc(pdfPath, od)) return false;
    int n = FPDF_GetPageCount(od.doc);
    out.clear();
    int okPages = 0;
    for (int p = 0; p < n; p++) {
        PageText pt;
        if (extractOne(od.doc, p, pt, st)) { out.push_back(std::move(pt)); okPages++; }
        else { PageText empty; empty.page = p; empty.wPt = 0; empty.hPt = 0; out.push_back(std::move(empty)); }
    }
    FPDF_CloseDocument(od.doc);
    return okPages > 0;
}

// ---------------------------------------------------------------- run → TextBox
TextBox runToTextBox(const ExtractedRun& r, double wPt, double hPt, double dpi) {
    TextBox b;
    if (wPt <= 0 || hPt <= 0) return b;
    b.x = (float)(r.l / wPt);
    b.y = (float)(1.0 - r.t / hPt);          // PDF y↑ → 画布 y↓
    b.w = (float)((r.r - r.l) / wPt);
    b.h = (float)((r.t - r.b) / hPt);
    b.text = cpsToUtf8(r.cps);
    b.fontFamily = r.familyName.empty() ? r.baseFontName : r.familyName;
    b.fontSizePx = (float)((double)r.fontSizePt * dpi / 72.0);
    memcpy(b.color, r.fill, 4);
    b.italic = r.italic ? 1 : 0;
    b.bold = r.bold ? 1 : 0;
    b.weight = r.weight;
    // 加边(描边渲染模式): 宽度/颜色还原
    if (r.renderMode == 1 || r.renderMode == 2 || r.renderMode == 5 || r.renderMode == 6) {
        b.outlineWidthPx = (float)((double)r.strokeWidth * dpi / 72.0);
        memcpy(b.outlineColor, r.stroke, 4);
    }
    // 3D 预留槽: 字符旋转进 4x4(绕 z)
    if (std::abs(r.angleRad) > 1e-6f) {
        float c = std::cos(r.angleRad), s = std::sin(r.angleRad);
        float m[16] = {c, -s, 0, 0, s, c, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        memcpy(b.transform, m, sizeof m);
    }
    TextRunSrc src;
    src.objIndex = r.objIndex;
    src.hash = r.hash;
    b.srcRuns.push_back(src);
    b.originHash = textBoxQuantHash(b);   // 提取基线(未编辑判定: 签名未变)
    return b;
}

// ---------------------------------------------------------------- 背景剥离
int removeTopLevelTextObjects(FPDF_PAGE page) {
    if (!page) return 0;
    std::vector<FPDF_PAGEOBJECT> doomed;
    int nObj = FPDFPage_CountObjects(page);
    for (int i = 0; i < nObj; i++) {
        FPDF_PAGEOBJECT o = FPDFPage_GetObject(page, i);
        if (o && FPDFPageObj_GetType(o) == FPDF_PAGEOBJ_TEXT) doomed.push_back(o);
    }
    int removed = 0;
    for (FPDF_PAGEOBJECT o : doomed)
        if (FPDFPage_RemoveObject(page, o)) removed++;
    return removed;
}

} // namespace pdftxt

