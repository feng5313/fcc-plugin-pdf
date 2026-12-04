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
    float fontSizePt = 0.f;                 // 有效字号(pt): Tf×Tm矩阵垂直缩放(#2983-R12)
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

// (#2995) 提取产物代际: 提取算法变更时递增(防磁盘缓存陈旧)。提取产物
// 容器".fcc.json"条目写入 "pdf_extract_rev"; 缓存命中须等于本常量, 否则重提取覆盖。
// (#2983-R6) 3 = 图层 z 序不相交重排合并(层分组结构变化, 旧产物层数/分组过时)
// (#2983-R12) 4 = 有效字号口径修正(Tf×Tm缩放): fontSizePx/runQuantHash 变化,
// 旧产物 fontSizePx 偏大(矩阵缩放字体)须失效重提取
constexpr int kExtractRev = 4;

// (#2995) 行级+段落级聚合: 段内 runs → TextBox 列表(修"每字一框": 逐字排版
// PDF 每字符一个文本对象 → 基线行分组 + 行内 l 升序 + 样式一致 + 间隙/标点规则
// 切段, 段=一行; 风主#15216 再作行间段落聚合: 连续行按垂直间隙/左缘差/行高
// 变化/样式规则链式并成多行段落框(text 含 \n, LH=实测行高/字号精确值, OG 锚=
// 首行首字符 origin, srcRuns=全部行成员 objIndex 升序, 几何=全段 union)。
// 旋转(|angleRad|>1e-6)或缺 origin 的 run 不参与聚合, 独立成框(runToTextBox
// 同款); 单成员段/单行框输出等价 runToTextBox; 输出框序按首成员 objIndex 升序
// (srcRuns 按成员 objIndex 升序 — 写回逐对象配对锚)。
std::vector<TextBox> runsToTextBoxes(const std::vector<ExtractedRun>& runs,
                                     double wPt, double hPt, double dpi);

// UTF-32 cps → UTF-8
std::string cpsToUtf8(const std::vector<uint32_t>& cps);

// (#需求⑧) 背景剥离: 删除页内全部**顶层** TEXT 对象(FORM 内文字不动, 仍留背景)
// 调用方须持 pdfium 锁; 返回删除对象数。必须在 GenerateContent 之前调用。
int removeTopLevelTextObjects(FPDF_PAGE page);

} // namespace pdftxt
