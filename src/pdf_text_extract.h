// pdf_text_extract.h — (#2947) PDFium 文本提取 → 文本图层数据
// 提取粒度 = 顶层 FPDF_PAGEOBJ_TEXT 对象(一个对象 = 一个 run; FORM 内文字不捕获,
// 留背景位图 — 与 #2944 "含杂FORM不可提取"策略一致)。
// ⚠️实测纪律: FPDFText_GetTextObject 的对象句柄由 textpage 拥有,
//   所有对象侧 API(FPDFTextObj_*/FPDFFont_*)必须在 FPDFText_ClosePage 之前完成。
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#define NOMINMAX
#include "fpdfview.h"
#include "pdf_text_format.h"

namespace pdftxt {

struct ExtractedRun {
    int objIndex = -1;                     // 顶层对象序号(z 序; -1=非顶层未捕获)
    FPDF_PAGEOBJECT liveObj = nullptr;     // 提取时刻的对象指针(写回删除用; 仅当页
                                           // 处理期内有效 — 先集指针后删, 免索引漂移)
    std::string baseFontName;              // PostScript base name(含子集前缀)
    std::string familyName;                // 家族名(可空)
    float fontSizePt = 0.f;
    uint8_t fill[4] = {0, 0, 0, 255};      // 填充色 RGBA
    uint8_t stroke[4] = {0, 0, 0, 255};
    float strokeWidth = 0.f;
    int renderMode = 0;                    // FPDF_TEXT_RENDERMODE
    float angleRad = 0.f;                  // 首字符旋转角(弧度)
    bool italic = false, bold = false;     // 名称/字重启发
    int weight = 400;
    std::vector<uint32_t> cps;             // 逐字符 Unicode(已过滤 PDFium 生成字符)
    std::vector<float> ox, oy;             // 逐字符 origin(user space pt, y↑)
    double l = 0, r = 0, b = 0, t = 0;     // run 包围盒(pt)
    uint64_t hash = 0;                     // 量化签名(自有对象标记范畴)
};

struct PageText {
    int page = -1;
    double wPt = 0, hPt = 0;
    std::vector<ExtractedRun> runs;        // 按对象 z 序
};

struct TextExtractStats {
    int pagesOk = 0, pagesFailed = 0;
    int runsCaptured = 0, charsCaptured = 0;
    int generatedSkipped = 0;              // PDFium 生成的空格/换行(不计入原字符)
    int runsInFormSkipped = 0;             // FORM 内文字(留背景)
};

// run 量化签名(坐标×1e4 取整; 免疫浮点往返噪声)
uint64_t runQuantHash(const ExtractedRun& r);

// 单页提取(私有 doc 载入, 不触碰磁盘)
bool extractPageTexts(const std::string& pdfPath, int page, PageText& out, TextExtractStats* st);
// 已载入页直接提取(写回侧新基线重提用; 须在 FPDFText_ClosePage 前完成全部对象侧调用)
bool extractLoadedPageText(FPDF_PAGE page, FPDF_TEXTPAGE tp, PageText& out, TextExtractStats* st);
// 全页提取
bool extractAllPagesTexts(const std::string& pdfPath, std::vector<PageText>& out, TextExtractStats* st);

// run → 画布归一化 TextBox(画布像素 = wPt*dpi/72; y 向下)
TextBox runToTextBox(const ExtractedRun& r, double wPt, double hPt, double dpi);

// UTF-32 cps → UTF-8
std::string cpsToUtf8(const std::vector<uint32_t>& cps);

// (#需求⑧) 背景剥离: 删除页内全部**顶层** TEXT 对象(FORM 内文字不动, 仍留背景)
// 调用方须持 pdfium 锁; 返回删除对象数。必须在 GenerateContent 之前调用。
int removeTopLevelTextObjects(FPDF_PAGE page);

} // namespace pdftxt
