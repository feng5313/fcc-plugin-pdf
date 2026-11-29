// pdf_edit_bridge.h — v47 通用编辑提供者协议桥接实现
// makeEditProject: PDF→fcc 矢量工程(当前页); saveBackToSource: 工程→PDF 写回
// 静态缓冲返回(宿主立即拷贝); 当前页由 pdf_plugin 翻页状态同步
#pragma once

namespace pdfbridge {

// 插件翻页状态同步(主线程; -1=未知按 0 处理)
void setCurrentPage(int page);
int currentPage();

// v47 钩子: 源文件 → 可编辑 .fcc 工程路径(静态缓冲; nullptr=失败/不支持)
const char* makeEditProject(const char* sourcePath);

// v47 钩子: 编辑保存后写回源文件; 返回 1=成功 0=失败
// 写回模式读工程 metadata fcc_writeback_mode(objects 默认/annot 批注)
int saveBackToSource(const char* sourcePath, const char* projectPath);

} // namespace pdfbridge
