// pdf_writeback.cpp — fcc→PDF 写回实现
// objects 模式: 对称删除(全部 PATH 含 FORM 内) → fcc 曲线重建矢量路径 →
//   GenerateContent → SaveAsCopy 临时文件 → 原子替换
// annot 模式: 内容不动 → R:→SQUARE/其余→INK 批注叠加
#include "pdf_writeback.h"
#include "pdf_vector_extract.h"
#include <cstdio>
#include <cstring>
#include <cmath>
#include <vector>
#include <string>
#include <mutex>
#include <algorithm>
#define NOMINMAX
#include "fpdfview.h"
#include "fpdf_edit.h"
#include "fpdf_annot.h"
#include "fpdf_save.h"
#ifdef _WIN32
#include <windows.h>
#endif

namespace pdfwb {

using pdffcc::FccCurve;
using pdffcc::FccProjectIn;
using pdffcc::FccLayerIn;

// ------------------------------------------------ metadata JSON 字段提取(最小实现)
static bool jsonGetString(const std::string& json, const char* key, std::string& out) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = json.find(pat);
    if (p == std::string::npos) return false;
    p = json.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    p++;
    while (p < json.size() && (json[p] == ' ' || json[p] == '\t')) p++;
    if (p >= json.size() || json[p] != '"') return false;
    p++;
    out.clear();
    while (p < json.size() && json[p] != '"') {
        if (json[p] == '\\' && p + 1 < json.size()) p++;  // 转义取原字符(路径场景够用)
        out.push_back(json[p]);
        p++;
    }
    return p < json.size();
}

static double jsonGetNumber(const std::string& json, const char* key, double def) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = json.find(pat);
    if (p == std::string::npos) return def;
    p = json.find(':', p + pat.size());
    if (p == std::string::npos) return def;
    return atof(json.c_str() + p + 1);
}

// ------------------------------------------------ 文件 IO(UTF-8→宽)
static bool readAllBytes(const std::string& utf8Path, std::vector<uint8_t>& out) {
    out.clear();
#ifdef _WIN32
    std::wstring w;
    w.resize(MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0) - 1);
    MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, w.data(), (int)w.size() + 1);
    FILE* f = _wfopen(w.c_str(), L"rb");
#else
    FILE* f = fopen(utf8Path.c_str(), "rb");
#endif
    if (!f) return false;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    fclose(f);
    return !out.empty();
}

static std::wstring toWide(const std::string& u8) {
    std::wstring w;
#ifdef _WIN32
    w.resize(MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), -1, nullptr, 0) - 1);
    MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), -1, w.data(), (int)w.size() + 1);
#else
    w.assign(u8.begin(), u8.end());
#endif
    return w;
}

// 原子替换: tmp → dest(存在则覆盖)
static bool replaceFile(const std::string& tmpPath, const std::string& destPath) {
#ifdef _WIN32
    // 先尝试直接改名, 失败(目标被锁)则复制内容+删除
    if (MoveFileExW(toWide(tmpPath).c_str(), toWide(destPath).c_str(),
                    MOVEFILE_REPLACE_EXISTING))
        return true;
    // 回退: 复制+删(非原子但可用)
    if (CopyFileW(toWide(tmpPath).c_str(), toWide(destPath).c_str(), FALSE)) {
        DeleteFileW(toWide(tmpPath).c_str());
        return true;
    }
    return false;
#else
    return ::rename(tmpPath.c_str(), destPath.c_str()) == 0;
#endif
}

// ------------------------------------------------ SaveAsCopy 写文件
namespace {
// 上下文结构: FPDF_FILEWRITE 必须为首字段(WriteBlock 的 self 即 &ctx->fw)
struct FileWriterCtx {
    FPDF_FILEWRITE fw;
    FILE* f = nullptr;
    bool ok = true;
};
static int fileWriteBlock(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
    FileWriterCtx* ctx = (FileWriterCtx*)self;
    if (!ctx->f || (size > 0 && fwrite(data, 1, size, ctx->f) != size))
        { ctx->ok = false; return 0; }
    return 1;
}
} // namespace

// ------------------------------------------------ 递归删除(与提取对称)
// 只删顶层 PATH + 顶层 FORM(整删): SaveAsCopy 不重建 FORM stream, 内部删除
// 无法持久化 → FORM 内曲线提取时已展平到顶层坐标, 写回重建于顶层
static void removeAllPaths(FPDF_PAGE page, int& removedCount) {
    struct Rec { FPDF_PAGEOBJECT obj; };
    std::vector<Rec> recs;
    struct W {
        std::vector<Rec>* r;
        void walk(FPDF_PAGEOBJECT obj) {
            int type = FPDFPageObj_GetType(obj);
            if (type == FPDF_PAGEOBJ_PATH || type == FPDF_PAGEOBJ_FORM)
                r->push_back({obj});
        }
    } w{&recs};
    int n = FPDFPage_CountObjects(page);
    for (int i = 0; i < n; i++) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
        if (obj) w.walk(obj);
    }
    for (const auto& r : recs)
        if (FPDFPage_RemoveObject(page, r.obj)) removedCount++;
}

// ------------------------------------------------ fcc 曲线 → PDF 路径对象
static FPDF_PAGEOBJECT buildPathObject(const FccCurve& c, double wPt, double hPt, double dpi) {
    FPDF_PAGEOBJECT obj = FPDFPageObj_CreateNewPath(0, 0);
    if (!obj) return nullptr;
    bool first = true;
    for (size_t i = 0; i < c.xs.size(); i++) {
        double px = (double)c.xs[i] * wPt;
        double py = (1.0 - (double)c.ys[i]) * hPt;
        float fx = (float)px, fy = (float)py;
        if (first) {
            if (!FPDFPath_MoveTo(obj, fx, fy)) { FPDFPageObj_Destroy(obj); return nullptr; }
            first = false;
        } else {
            if (!FPDFPath_LineTo(obj, fx, fy)) { FPDFPageObj_Destroy(obj); return nullptr; }
        }
    }
    if (!c.open && c.xs.size() >= 3) FPDFPath_Close(obj);
    // 样式
    if (c.fill) {
        FPDFPageObj_SetFillColor(obj, c.c1[0], c.c1[1], c.c1[2], c.c1[3]);
        FPDFPath_SetDrawMode(obj, FPDF_FILLMODE_WINDING, 0);
    } else {
        FPDFPageObj_SetStrokeColor(obj, c.line[0], c.line[1], c.line[2], c.line[3]);
        float wPtStroke = (float)((double)c.size * 72.0 / dpi);
        if (wPtStroke < 0.1f) wPtStroke = 0.1f;
        FPDFPageObj_SetStrokeWidth(obj, wPtStroke);
        FPDFPath_SetDrawMode(obj, FPDF_FILLMODE_NONE, 1);
    }
    return obj;
}

// ------------------------------------------------ fcc 曲线 → PDF 批注(annot 模式)
// R: 矩形 → SQUARE(边框); 其余 → INK 墨迹(AddInkStroke 点列)
static bool buildAnnot(FPDF_PAGE page, const FccCurve& c, double wPt, double hPt, double dpi) {
    if (c.xs.empty()) return false;
    FPDF_ANNOTATION_SUBTYPE sub = c.isRect ? FPDF_ANNOT_SQUARE : FPDF_ANNOT_INK;
    FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(page, sub);
    if (!annot) return false;
    if (c.isRect) {
        // 矩形批注: SetRect(锚点包围盒)
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (size_t i = 0; i < c.xs.size(); i++) {
            float px = (float)((double)c.xs[i] * wPt);
            float py = (float)((1.0 - (double)c.ys[i]) * hPt);
            x0 = std::min(x0, px); y0 = std::min(y0, py);
            x1 = std::max(x1, px); y1 = std::max(y1, py);
        }
        FS_RECTF r;
        r.left = x0; r.top = y1; r.right = x1; r.bottom = y0;  // top=大 y(左上角)
        if (!FPDFAnnot_SetRect(annot, &r)) { FPDFPage_CloseAnnot(annot); return false; }
    } else {
        // INK 墨迹: 锚点序列一划
        std::vector<FS_POINTF> pts(c.xs.size());
        for (size_t i = 0; i < c.xs.size(); i++) {
            pts[i].x = (float)((double)c.xs[i] * wPt);
            pts[i].y = (float)((1.0 - (double)c.ys[i]) * hPt);
        }
        if (FPDFAnnot_AddInkStroke(annot, pts.data(), pts.size()) < 0) {
            FPDFPage_CloseAnnot(annot);
            return false;
        }
    }
    // 颜色: 描边色(INK/SQUARE 边框渲染, Color=边框色, InteriorColor=填充色)
    const uint8_t* col = c.fill ? c.c1 : c.line;
    FPDFAnnot_SetColor(annot, FPDFANNOT_COLORTYPE_Color, col[0], col[1], col[2],
                       c.fill ? (unsigned)c.c1[3] : (unsigned)c.line[3]);
    FPDFPage_CloseAnnot(annot);
    return true;
}

// ------------------------------------------------ 主流程
bool writebackFccToPdf(const std::string& fccPath,
                       const std::string& mode,
                       const std::string& overridePdf,
                       std::string* outPdfPath,
                       WritebackStats* outStats) {
    WritebackStats stats;
    bool ok = false;
    std::string resultPdf;
    do {
        // 1. 读工程
        FccProjectIn proj;
        if (!pdffcc::loadFccProjectCurves(fccPath, proj)) break;
        // 2. 源 PDF/页/dpi/pt 画布
        std::string pdfPath = overridePdf;
        if (pdfPath.empty())
            jsonGetString(proj.metadataJson, "pdf_edit_source", pdfPath);
        if (pdfPath.empty()) break;
        int pageIndex = (int)jsonGetNumber(proj.metadataJson, "pdf_page", 0);
        double dpi = jsonGetNumber(proj.metadataJson, "pdf_dpi", 96.0);
        if (dpi <= 1.0) dpi = 96.0;
        double wPt = jsonGetNumber(proj.metadataJson, "pdf_canvas_pt_w", 0);
        double hPt = jsonGetNumber(proj.metadataJson, "pdf_canvas_pt_h", 0);
        // 3. 读 PDF
        std::vector<uint8_t> pdfBytes;
        if (!readAllBytes(pdfPath, pdfBytes)) break;
        std::lock_guard<std::mutex> lk(*pdfvec::pdfvecLock());
        pdfvec::ensurePdfiumInit();
        FPDF_DOCUMENT doc = FPDF_LoadMemDocument(pdfBytes.data(), (int)pdfBytes.size(), nullptr);
        if (!doc) break;
        do {
            int pageCount = FPDF_GetPageCount(doc);
            if (pageIndex < 0 || pageIndex >= pageCount) break;
            FPDF_PAGE page = FPDF_LoadPage(doc, pageIndex);
            if (!page) break;
            do {
                if (wPt <= 0 || hPt <= 0) {
                    wPt = FPDF_GetPageWidth(page);
                    hPt = FPDF_GetPageHeight(page);
                    if (wPt <= 0 || hPt <= 0) break;
                }
                bool annotMode = (mode == "annot");
                if (annotMode) {
                    // ---- 批注模式: 原内容不动, 曲线叠加批注 ----
                    for (const auto& l : proj.layers) {
                        if (!l.visible || l.type != "curve") continue;
                        for (const auto& c : l.curves) {
                            if (buildAnnot(page, c, wPt, hPt, dpi)) stats.annotsWritten++;
                        }
                    }
                } else {
                    // ---- objects 模式: 对称删除全部 PATH → 曲线重建 ----
                    removeAllPaths(page, stats.pathsRemoved);
                    for (const auto& l : proj.layers) {
                        // 底→顶: 填充先画, 描边后画(层序即绘制序)
                        if (!l.visible || l.type != "curve") continue;
                        for (const auto& c : l.curves) {
                            FPDF_PAGEOBJECT obj = buildPathObject(c, wPt, hPt, dpi);
                            if (obj) {
                                if (FPDFPage_InsertObject(page, obj))
                                    stats.objectsWritten++;
                                else
                                    FPDFPageObj_Destroy(obj);
                            }
                        }
                    }
                }
                if (!FPDFPage_GenerateContent(page)) break;
                // ---- SaveAsCopy → 临时文件 → 原子替换 ----
                std::string tmpPath = pdfPath + ".fccwb.tmp";
                {
                    FILE* tf = nullptr;
#ifdef _WIN32
                    tf = _wfopen(toWide(tmpPath).c_str(), L"wb");
#else
                    tf = fopen(tmpPath.c_str(), "wb");
#endif
                    if (!tf) break;
                    FileWriterCtx ctx;
                    ctx.f = tf;
                    memset(&ctx.fw, 0, sizeof ctx.fw);
                    ctx.fw.version = 1;
                    ctx.fw.WriteBlock = fileWriteBlock;
                    bool saved = FPDF_SaveAsCopy(doc, &ctx.fw, 0) != 0;
                    fclose(tf);
                    if (!saved || !ctx.ok) {
                        remove(tmpPath.c_str());
                        break;
                    }
                }
                if (!replaceFile(tmpPath, pdfPath)) {
                    remove(tmpPath.c_str());
                    break;
                }
                resultPdf = pdfPath;
                ok = true;
            } while (false);
            FPDF_ClosePage(page);
        } while (false);
        FPDF_CloseDocument(doc);
    } while (false);
    if (outStats) *outStats = stats;
    if (outPdfPath) *outPdfPath = resultPdf;
    return ok;
}

bool hasPdfEditSource(const std::string& fccPath, std::string* outPdfPath, int* outPage) {
    FccProjectIn proj;
    if (!pdffcc::loadFccProjectCurves(fccPath, proj)) return false;
    std::string p;
    if (!jsonGetString(proj.metadataJson, "pdf_edit_source", p) || p.empty()) return false;
    if (outPdfPath) *outPdfPath = p;
    if (outPage) *outPage = (int)jsonGetNumber(proj.metadataJson, "pdf_page", 0);
    return true;
}

} // namespace pdfwb
