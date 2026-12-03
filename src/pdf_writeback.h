// pdf_writeback.h — fcc 矢量工程 → PDF 写回(编辑闭环出口)
// 两种模式:
//   objects(默认): 按 fcc_page 分组逐页处理 —
//     · 页签名(fcc_page_sigs 基线)与当前工程一致 = 未编辑页, 整页跳过
//       (不载入/不删/不重建, 全 0 页时不落盘 = 源文件字节级不动);
//     · 被修改页: 识别 captured 对象(pdf_obj_sigs 量化 hash 匹配 = 提取时
//       已等价捕获的那批) → 全页对象 remove→按 z 序 reinsert: [底层矢量曲线
//       重建][未捕获对象原样保留][矢量曲线重建] → GenerateContent
//       (未捕获的文字/图像/含杂FORM 原样保留, z 序还原提取时分槽);
//     · (#14960) 插入的新页(page>=源页数): FPDFPage_New 在锚点页之前插入。
//     写回后更新工程基线(.fcc metadata + sidecar 的 pdf_page_sigs/pdf_obj_sigs)
//     → 幂等: 未再编辑的下一次保存 0 页重写、文件不动。
//   annot(标记批注): 原 PDF 内容不动(叠加语义) → 曲线 → PDF 批注
//                    (R:矩形→SQUARE/其余→INK 墨迹) → 保存
// 源 PDF 路径/页码/dpi 从工程 metadata(pdf_edit_source/pdf_page/pdf_dpi)解析。
// (#2944) 逐页几何基准取 metadata pdf_pages [{"p","w","h"}](缺失则按该页实际
//   pt 尺寸); 全部页完成后单次 SaveAsCopy 原子替换。
// (#15332) 原生工程(metadata 无 fcc_edit_source, 另存为.pdf 目标由 overridePdf
//   给出): 新建文档路径 — FPDF_CreateNewDocument 整份重建覆盖目标(忽略已有
//   内容); 页几何 pt=canvasPx*72/dpi(dpi 取 pdf_dpi, 无键回退 150=编辑画布
//   口径); 曲线层 buildPathObject/像素层(非 curve/text 有 src)按摆放矩阵
//   NewImageObj/文本层 writePageTextObjects。导出快照语义(#3013): 不注入
//   fcc_edit_source/基线, 工程不绑定目标, 每次另存按工程整份重建。
#pragma once
#include <string>
#include "pdf_fcc_format.h"

namespace pdfwb {

struct WritebackStats {
    int pathsRemoved = 0;    // objects 模式删除的 captured 顶层对象数(全部写回页累计)
    int objectsWritten = 0;  // objects 模式写入的路径对象数
    int annotsWritten = 0;   // annot 模式写入的批注数
    int pagesWritten = 0;    // (#2944) 实际写回并重建内容流的页数(含新建页)
    int pagesCreated = 0;    // (#14960) 「插入的新页」(id>=源页数)在文档中新建追加的页数
    int pagesSkipped = 0;    // (#2944) 归宿页失效(载入失败/尺寸无效)被丢弃的分组页数
    int pagesUnmodified = 0; // (#2944) 页签名一致被整页跳过的真实页数(文件字节不动)
};

// fcc 工程写回 PDF(源文件来自 metadata pdf_edit_source; overridePdf 非空则用之)
// mode: "objects" | "annot"
// outPdfPath: 输出实际写回的 PDF 路径(调用方缓冲)
bool writebackFccToPdf(const std::string& fccPath,
                       const std::string& mode,
                       const std::string& overridePdf,
                       std::string* outPdfPath,
                       WritebackStats* outStats);

// 工程 metadata 是否含有效写回信息(pdf_edit_source 存在)
bool hasPdfEditSource(const std::string& fccPath, std::string* outPdfPath, int* outPage);

} // namespace pdfwb
