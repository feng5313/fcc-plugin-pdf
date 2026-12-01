#pragma once
// ============================================================================
// fcc_pdf_plugin — 版本号
// 版本号由 pdf_version_gen.cpp (CMake 自动生成, 见 CMakeLists.txt 版本段)
// 提供, 仅该文件受版本变化影响, 避免全量重编译。
// build 段固定 3 位零填充 (如 "0.2.001")。
// ============================================================================

extern const char g_pdf_plugin_version[];      // "0.2.001"
extern const char g_pdf_plugin_description[];  // 插件描述(宿主扩展页显示, 带版本号)

// 兼容宏接口: 调用方代码无需修改
#define PDF_PLUGIN_VERSION_STR g_pdf_plugin_version
