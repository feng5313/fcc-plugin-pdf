// pdf_text_writeback.cpp — (#2947) 文本图层写回实现
// (#2994) 编辑框写回复用原对象嵌入字体(FPDFTextObj_GetFont, 句柄挂doc生命周期,
// 禁FPDFFont_Close); 新建框/查不到才嵌入 fontPath 文件(零新增嵌入优先)。
#include "pdf_text_writeback.h"
#include "pdf_text_format.h"
#include "pdf_paths.h"
#include "fpdf_text.h"
#include "fpdf_edit.h"
#include <cstdio>
#include <map>
#include <cstring>
#include <cmath>

namespace pdftxt {

// ---------------------------------------------------------------- helpers
static std::u16string utf8ToUtf16(const std::string& s) {
    std::u16string w;
    for (size_t i = 0; i < s.size();) {
        unsigned c = (unsigned char)s[i];
        uint32_t cp = c; size_t adv = 1;
        if (c >= 0xF0 && i + 3 < s.size()) { cp = ((c & 7) << 18) | ((s[i+1] & 63) << 12) | ((s[i+2] & 63) << 6) | (s[i+3] & 63); adv = 4; }
        else if (c >= 0xE0 && i + 2 < s.size()) { cp = ((c & 15) << 12) | ((s[i+1] & 63) << 6) | (s[i+2] & 63); adv = 3; }
        else if (c >= 0xC0 && i + 1 < s.size()) { cp = ((c & 31) << 6) | (s[i+1] & 63); adv = 2; }
        i += adv;
        if (cp >= 0x10000) { w += (char16_t)(0xD800 + ((cp - 0x10000) >> 10)); w += (char16_t)(0xDC00 + ((cp - 0x10000) & 0x3FF)); }
        else if (cp >= 0xD800 && cp < 0xE000) continue;   // 孤代理
        else w += (char16_t)cp;
    }
    return w;
}

// 字体缓存(文档级: FPDF_FONT 句柄挂 doc; Close 后对象自持引用)
static FPDF_FONT loadFontCached(FPDF_DOCUMENT doc, const std::string& path,
                                std::map<std::string, FPDF_FONT>& cache, int* failCount) {
    if (path.empty()) return nullptr;
    auto it = cache.find(path);
    if (it != cache.end()) return it->second;
    FPDF_FONT f = nullptr;
#ifdef _WIN32
    FILE* fp = _wfopen(pdfpaths::pdfWideFromUtf8(path).c_str(), L"rb");
#else
    FILE* fp = fopen(path.c_str(), "rb");
#endif
    if (fp) {
        fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
        if (n > 0) {
            std::vector<uint8_t> data((size_t)n);
            if (fread(data.data(), 1, (size_t)n, fp) == (size_t)n)
                f = FPDFText_LoadFont(doc, data.data(), (uint32_t)n, FPDF_FONT_TRUETYPE, TRUE);
        }
        fclose(fp);
    }
    if (!f && failCount) (*failCount)++;
    cache[path] = f;
    return f;
}

// 布局行 → 真实 PDF 文本对象(自然字距; 加边=描边渲染模式; 阴影不进 PDF→属性注记)
static FPDF_PAGEOBJECT buildLineTextObj(FPDF_DOCUMENT doc, FPDF_FONT font,
                                        float fontSizePt, const std::string& utf8,
                                        float xPt, float yPt, const uint8_t fill[4],
                                        float outlineWidthPt, const uint8_t outlineColor[4],
                                        int* outlineCount) {
    FPDF_PAGEOBJECT t = FPDFPageObj_CreateTextObj(doc, font, fontSizePt);
    if (!t) return nullptr;
    std::u16string w = utf8ToUtf16(utf8);
    if (w.empty()) { FPDFPageObj_Destroy(t); return nullptr; }
    if (!FPDFText_SetText(t, reinterpret_cast<FPDF_WIDESTRING>(w.c_str()))) { FPDFPageObj_Destroy(t); return nullptr; }
    FPDFPageObj_Transform(t, 1, 0, 0, 1, xPt, yPt);
    FPDFPageObj_SetFillColor(t, fill[0], fill[1], fill[2], fill[3]);
    if (outlineWidthPt > 0.f) {
        if (FPDFTextObj_SetTextRenderMode(t, FPDF_TEXTRENDERMODE_FILL_STROKE)) {
            FPDFPageObj_SetStrokeColor(t, outlineColor[0], outlineColor[1], outlineColor[2], outlineColor[3]);
            FPDFPageObj_SetStrokeWidth(t, outlineWidthPt);
            if (outlineCount) (*outlineCount)++;
        }
    }
    return t;
}

// ---------------------------------------------------------------- 主流程
bool textBoxUnedited(const TextBox& b) {
    if (b.originHash == 0) return false;                    // 无基线=新建/未知 → 视为需重建
    if (!b.lines.empty()) return false;                     // 有布局结果=编辑产物
    return b.originHash == textBoxQuantHash(b);
}

bool writePageTextObjects(FPDF_DOCUMENT doc, FPDF_PAGE page,
                           double wPt, double hPt, double dpi,
                           std::vector<TextBox>& boxes,
                           const std::vector<ExtractedRun>& liveRuns,
                           const std::set<uint64_t>& baseRunHashes,
                           TextWritebackStats* st) {
    if (!doc || !page || wPt <= 0 || hPt <= 0) return false;
    const double px = wPt * dpi / 72.0, py = hPt * dpi / 72.0;   // 画布像素
    // ---- 1. 活对象分类: kept(未编辑框引用 hash 计数配对) / doomed(超出部分)
    // 同 hash 多对象按 liveRuns 序号配对: 前 keepCount 个保留, 超出=编辑框
    // 让出的引用 → 删除(hash 等价 → 保谁删谁渲染不变)
    // 软匹配兜底: 写回 SaveAsCopy 重序列化浮点噪声使个别 run hash 漂移(跨
    // q1e4 量化边界, 实测 ~1/14) — 漂移 hash 不被任何框引用 → 与未编辑框按
    // 内容等价(text 相同+几何邻近+字号容差)配对 kept, 防误删丢内容。
    std::map<uint64_t, int> keepCount, seen;
    std::set<uint64_t> refHashes;   // 全部框 srcRuns 引用过的 hash(含编辑框旧引用)
    for (const auto& b : boxes) {
        if (textBoxUnedited(b))
            for (const auto& s : b.srcRuns) keepCount[s.hash]++;
        for (const auto& s : b.srcRuns) refHashes.insert(s.hash);
    }
    auto softMatch = [&](const ExtractedRun& lr) -> bool {
        if (refHashes.count(lr.hash)) return false;   // 有精确引用(计数超出=编辑让出)
        std::string t = cpsToUtf8(lr.cps);
        if (t.empty()) return false;
        const double bx = lr.l / wPt, by = (hPt - lr.t) / hPt;
        const double bw = (lr.r - lr.l) / wPt, bh = (lr.t - lr.b) / hPt;
        const double sz = (double)lr.fontSizePt * dpi / 72.0;
        for (const auto& b : boxes) {
            if (!textBoxUnedited(b) || b.srcRuns.empty() || b.text != t) continue;
            if (std::fabs((double)b.x - bx) > 0.005 || std::fabs((double)b.y - by) > 0.005 ||
                std::fabs((double)b.w - bw) > 0.005 || std::fabs((double)b.h - bh) > 0.005)
                continue;
            if (std::fabs((double)b.fontSizePx - sz) > 0.02 * b.fontSizePx + 0.5) continue;
            return true;
        }
        return false;
    };
    std::vector<FPDF_PAGEOBJECT> doomed;
    // (#2994) 原对象字体(键=run hash): 删除前捕获; 句柄挂doc生命周期, 禁FPDFFont_Close
    std::map<uint64_t, FPDF_FONT> origFonts;
    for (const auto& lr : liveRuns) {
        if (lr.objIndex < 0) continue;
        bool captured = !baseRunHashes.empty() && baseRunHashes.count(lr.hash) != 0;
        if (!captured && !softMatch(lr)) continue;    // 从未捕获且无软匹配 → 不动
        if (seen[lr.hash]++ < keepCount[lr.hash] || softMatch(lr)) {
            if (st) st->runsKept++;
            continue;
        }
        // liveObj=提取时刻指针(先集后删模式, 免矢量/文本交叉删除的索引漂移)
        FPDF_PAGEOBJECT o = lr.liveObj;
        if (o && FPDFPageObj_GetType(o) == FPDF_PAGEOBJ_TEXT) {
            if (!origFonts.count(lr.hash)) {          // 同 hash 多对象取首个非空
                FPDF_FONT f = FPDFTextObj_GetFont(o); // 须在 RemoveObject 前取
                if (f) origFonts.emplace(lr.hash, f); // 句柄可能为 null(防御跳过)
            }
            doomed.push_back(o);
        }
        else if (st) st->buildFail++;            // 对象已失效(防御, 原子中止)
    }
    // ---- 2. 删除 doomed(先集指针后删, 避免索引漂移)
    for (FPDF_PAGEOBJECT o : doomed) {
        if (!FPDFPage_RemoveObject(page, o)) { if (st) st->buildFail++; return false; }
        if (st) st->runsRemoved++;
    }
    // ---- 3. 重建: 已编辑框(srcRuns 引用对象已随 2 删除) / 新建框
    std::map<std::string, FPDF_FONT> fontCache;
    int fontFail = 0, outlineCnt = 0, buildFail = 0;
    for (auto& b : boxes) {
        if (textBoxUnedited(b)) continue;
        bool isNew = b.srcRuns.empty();
        if (isNew) { if (st) st->boxesNew++; } else { if (st) st->boxesEdited++; }
        if (b.text.empty()) { b.srcRuns.clear(); continue; }   // 删空=删除语义
        // (#2994) 编辑框优先复用原对象嵌入字体(粗细与原文严格一致, 零新增嵌入);
        // 任一 srcRun hash 命中 origFonts 即用; 查不到或新建框才嵌入 fontPath 文件
        FPDF_FONT font = nullptr;
        if (!b.srcRuns.empty()) {
            for (const auto& s : b.srcRuns) {
                auto it = origFonts.find(s.hash);
                if (it != origFonts.end()) { font = it->second; break; }
            }
        }
        if (!font) font = loadFontCached(doc, b.fontPath, fontCache, &fontFail);
        if (!font) font = loadFontCached(doc, "C:\\Windows\\Fonts\\simhei.ttf", fontCache, &fontFail);
        if (!font) { buildFail++; continue; }
        float fontSizePt = (float)((double)b.fontSizePx * 72.0 / dpi);
        float outlineWidthPt = (float)((double)b.outlineWidthPx * 72.0 / dpi);
        // 布局行(无布局 → 单行回退: 优先 OG 精确 origin 锚; 旧 框左上+0.8×字号近似)
        std::vector<TextLine> lines = b.lines;
        if (lines.empty()) {
            TextLine ln;
            if (b.originX >= 0.f && b.baselineY >= 0.f) {   // (#2985) 原文首字符基线(精确对位)
                ln.x = b.originX * (float)px;               // 归一化→画布像素
                ln.y = b.baselineY * (float)py;
            } else {
                ln.x = b.x * (float)px;                       // 归一化→画布像素
                ln.y = b.y * (float)py + b.fontSizePx * 0.8f; // 框顶+0.8字号≈基线
            }
            ln.text = b.text;
            lines.push_back(std::move(ln));
        }
        for (const auto& ln : lines) {
            if (ln.text.empty()) continue;
            float xPt = (float)((double)ln.x / px * wPt);
            float yPt = (float)((1.0 - (double)ln.y / py) * hPt);   // 画布y↓基线 → PDF y↑
            FPDF_PAGEOBJECT t = buildLineTextObj(doc, font, fontSizePt, ln.text, xPt, yPt,
                                                 b.color, outlineWidthPt, b.outlineColor, &outlineCnt);
            if (!t) { buildFail++; continue; }
            if (!FPDFPage_InsertObject(page, t)) { FPDFPageObj_Destroy(t); buildFail++; continue; }
            if (st) st->textObjectsWritten++;
        }
        b.srcRuns.clear();   // 幂等: 重建后溯源失效
    }
    if (st) { st->fontLoadFail = fontFail; st->buildFail += buildFail; st->outlineObjects = outlineCnt; }
    for (auto& kv : fontCache) if (kv.second) FPDFFont_Close(kv.second);
    return buildFail == 0 || st->textObjectsWritten > 0;   // 全失败=致命; 有产出=可容忍
}

} // namespace pdftxt

