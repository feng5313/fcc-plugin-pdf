// pdf_writeback.h — fcc 矢量工程 → PDF 写回(编辑闭环出口)
// 两种模式:
//   objects(默认): 删除原 PDF 全部已转换 PATH(与提取对称) → fcc 曲线重建
//                  矢量路径对象(FPDFPath_MoveTo/LineTo) → GenerateContent →
//                  SaveAsCopy → 原子替换源文件(失败不破坏原文件)
//   annot(标记批注): 原 PDF 内容不动(叠加语义) → 曲线 → PDF 批注
//                  (R:矩形→SQUARE/其余→INK 墨迹) → 保存
// 源 PDF 路径/页码/dpi 从工程 metadata(pdf_edit_source/pdf_page/pdf_dpi)解析。
#pragma once
#include <string>
#include "pdf_fcc_format.h"

namespace pdfwb {

struct WritebackStats {
    int pathsRemoved = 0;    // objects 模式删除的原 PATH 数
    int objectsWritten = 0;  // objects 模式写入的路径对象数
    int annotsWritten = 0;   // annot 模式写入的批注数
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
