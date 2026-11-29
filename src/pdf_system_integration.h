// ============================================================================
// pdf_system_integration.h — PDF 插件系统级集成 (#2929)
// 插件 init/register_format 成功后由 pdf_plugin.cpp 调用:
//   1. Windows 文件类型注册 (仅 HKCU\Software\Classes, 无需管理员)
//   2. 资源管理器缩略图 Shell 扩展挂接 (复用主工程 FccThumb.dll 的 COM)
// 幂等 / 失败仅记日志不阻断插件加载 / 路径运行时推导每次重写(更新语义)。
// 环境变量 FCC_PDF_SYSREG_DISABLE=1 可跳过 (单元测试/排障用)。
// ============================================================================
#pragma once

#include "fcc_plugin_api.h"

namespace pdfsys {

/// 注册系统级集成 (.pdf 文件类型 + 缩略图 shellex)。
/// host 用于日志输出 (可为 nullptr: 静默执行, 不影响注册本身)。
/// 内部自捕获全部异常与注册失败, 绝不向调用方抛错。
void registerSystemIntegration(const FccHostApi* host);

}  // namespace pdfsys
