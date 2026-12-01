// pdf_text_writeback.h — (#2947) 文本图层 → 真实 PDF 文本对象写回
// 与 #2944 V5 签名机制共存:
//   · 未编辑页 = 页签名一致 → 整页跳过(pdf_writeback 上层, 本模块不参与);
//   · 未编辑框 = originHash 未变 → 原对象**保留不删**(字节级不动, z 序完美);
//   · 已编辑/新建/删除框: 已捕获对象 RemoveObject + FPDFPageObj_CreateTextObj
//     (宿主系统字体全量嵌入 FPDFText_LoadFont cid=1) + SetText(UTF-16) 重建为
//     **真实 PDF 文本对象**(非路径/非像素)。
// 调用时机: objects 模式页处理内、矢量重建之后、GenerateContent 之前; 持 pdfium 锁。
// 新基线: GenerateContent 后调用方用 extractLoadedPageText 重提本页 run hash 集。
#pragma once
#include <set>
#include <string>
#include <vector>
#include "pdf_text_extract.h"

namespace pdftxt {

struct TextWritebackStats {
    int runsRemoved = 0;          // 删除的原文本对象数(被编辑/被删除框的溯源 run)
    int runsKept = 0;             // 未编辑框的原对象保留数(不删不重建)
    int textObjectsWritten = 0;   // 新建真实 PDF 文本对象数(按布局行)
    int boxesEdited = 0, boxesNew = 0, boxesDeleted = 0;
    int fontLoadFail = 0, buildFail = 0;
    int outlineObjects = 0;       // 带加边(描边渲染模式)的新建对象数
};

// 页内文本写回。boxes=该页全部文本框(可被修改: 重建成功后清 srcRuns 保持幂等);
// liveRuns=当前页文本对象(重提取当前文件状态); baseRunHashes=提取时基线 run hash 集
// (不在其中=从未捕获 → 不动)。返回 false=致命失败(调用方原子中止整页)。
bool writePageTextObjects(FPDF_DOCUMENT doc, FPDF_PAGE page,
                           double wPt, double hPt, double dpi,
                           std::vector<TextBox>& boxes,
                           const std::vector<ExtractedRun>& liveRuns,
                           const std::set<uint64_t>& baseRunHashes,
                           TextWritebackStats* st);

// 框未编辑判定: 提取基线签名未变(originHash 相等且未布局)
bool textBoxUnedited(const TextBox& b);

} // namespace pdftxt
