// ============================================================================
// pdf_system_integration.h — PDF 插件系统级集成 (#2929)
// 插件 init/register_format 成功后由 pdf_plugin.cpp 调用:
//   1. Windows 文件类型注册 (仅 HKCU\Software\Classes, 无需管理员)
//   2. 资源管理器缩略图 Shell 扩展挂接 (复用主工程 FccThumb.dll 的 COM)
// 幂等 / 失败仅记日志不阻断插件加载 / 路径运行时推导每次重写(更新语义)。
// 环境变量 FCC_PDF_SYSREG_DISABLE=1 可跳过 (单元测试/排障用)。
// (#2940) 返回 false = 被 kill-switch 跳过/异常中止 — 调用方据此不再做
// 后续系统默认关联声明(host->register_system_association 同受 kill-switch
// 约束); 正常执行(含个别步骤失败)返回 true。
// ============================================================================
#pragma once

#include "fcc_plugin_api.h"

namespace pdfsys {

/// 注册系统级集成 (.pdf 文件类型 + 缩略图 shellex)。
/// host 用于日志输出 (可为 nullptr: 静默执行, 不影响注册本身)。
/// 内部自捕获全部异常与注册失败, 绝不向调用方抛错。
/// 返回 false 仅当 kill-switch 生效或整体异常中止。
bool registerSystemIntegration(const FccHostApi* host);

}  // namespace pdfsys
