// ============================================================================
// pdf_system_integration.cpp — PDF 插件系统级集成实现 (Windows, #2929)
//
// 风主指示: pdf 插件加载成功后, 插件自身负责添加系统文件类型支持,
// 并支持系统缩略图创建和更新。
//
// 全部镜像主工程 (只读参考, 键结构与其一致):
//   - src/file_association.cpp  writeProgIdTree/addShellExtensionInfoHKEY/
//     addToOpenWithProgids(FileExts+Classes 两处, #2934 补 Classes)/notifyShell/
//     assocLockAcquire (Local\FccAssocSerialize)
//   - src/shellext/fcc_thumb_ext.cpp DllRegisterServer 的每扩展名 4 键结构
//     (IThumbnailProvider{E357FCCD} + IExtractImage{BB2E617C} 双契约键,
//      挂 .ext\shellex 与 SystemFileAssociations\.ext\ShellEx)
//
// 设计要点:
//   1. 仅写 HKCU\Software\Classes (无需管理员); 不碰 UserChoice/UserChoiceLatest
//      (不抢用户默认应用 — Windows 由 UserChoice 权威裁决, 我们只注册为可用处理器)。
//   2. 复用主工程 FccThumb.dll 现有 COM (CLSID {4E8A2C71-...}), 不新建 COM 服务器:
//      CLSID 的 InprocServer32 归属主工程提升注册(regsvr32→HKLM)管辖 — HKLM 已有则
//      绝不写 HKCU 影子键避免遮蔽有效机器级注册; HKLM 没有才按主工程 DllRegisterServer
//      的 hklm=false 回退路径写 HKCU (ThreadingModel=Apartment + Approved)。
//   3. 路径全部运行时推导: 宿主 fcc.exe (GetModuleFileName(NULL)) / 插件自身 DLL /
//      同目录 FccThumb.dll。每次插件加载 IfChanged 重写 → fcc.exe 移动后路径自动最新
//      (更新语义); 无实际变更时不广播, 避免 Explorer 关联刷新风暴。
//   4. 跨进程串行化: 与主工程共用 Local\FccAssocSerialize 固定名互斥
//      (有界等待 + 泵消息, 超时降级无锁直跑 — 同主工程 AssocBatchLock 哲学)。
//   5. 失败安全: 任何一步失败仅 host->log 记录, 绝不阻断插件加载; 整体 try/catch。
//   6. 缩略图链路: FccThumb 对 .pdf 无扩展名门槛 (IPersistFile::Load 存完整路径),
//      注册 shellex 即接管; 生成侧 fcc.exe --gen-thumb 走插件管线的前提(主工程
//      thumb_gen_cli 普通图像分支装载插件宿主)见事务报告的主工程配合需求。
// ============================================================================
#include "pdf_system_integration.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winreg.h>  // WIN32_LEAN_AND_MEAN 下不随 windows.h 带入 (HKCU 等根键宏)
#include <shlobj.h>  // SHChangeNotify / SHCNE_ASSOCCHANGED

#include <cstdio>
#include <cstdarg>
#include <string>

#pragma comment(lib, "advapi32.lib")  // 注册表
#pragma comment(lib, "shell32.lib")   // SHChangeNotify

namespace pdfsys {

// ---------- 常量 (镜像主工程, 勿改动: 与 FccThumb.dll / fcc.exe 注册语义一致) ----------
static const wchar_t* kExtNoDot = L"pdf";  // 无前导点 (同主工程 getProgIdForExt 约定)
static const wchar_t* kProgId = L"fcc.pdf";  // 主工程 getProgIdForExt(L"pdf")
// FccThumb.dll 缩略图 COM (src/shellext/fcc_thumb_ext.cpp):
static const wchar_t* kThumbClsid = L"{4E8A2C71-6B3F-4D9E-9A45-2F7C81D0E5B3}";
static const wchar_t* kThumbFriendlyName = L"fcc Thumbnail Provider";
// {E357FCCD-A995-4576-B01F-234630154E96} = IThumbnailProvider 关联键
static const wchar_t* kThumbProviderKey = L"{E357FCCD-A995-4576-B01F-234630154E96}";
// {BB2E617C-0920-11d1-9A0B-00C04FC2D6C1} = IExtractImage 关联键 (★shell 经
// IPersistFile::Load 传完整路径 — FccThumb 的 .fcc_cache 定位依赖此契约)
static const wchar_t* kExtractImageKey = L"{BB2E617C-0920-11d1-9A0B-00C04FC2D6C1}";

// ---------- 日志 ----------
static const FccHostApi* s_host = nullptr;

static void sysLog(const char* fmt, ...) {
    if (!s_host || !s_host->log) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    s_host->log("[pdf-sys] %s", buf);
}

static std::string toUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(),
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(), &s[0], n, nullptr, nullptr);
    return s;
}

// ---------- 路径推导 (全部运行时, 无硬编码) ----------
static std::wstring modulePathOf(HMODULE m) {
    wchar_t buf[1024] = {};
    DWORD n = GetModuleFileNameW(m, buf, 1024);
    if (n == 0 || n >= 1024) return L"";
    return std::wstring(buf, n);
}

// 宿主进程 (fcc.exe) 完整路径
static std::wstring hostExePath() { return modulePathOf(nullptr); }

// 插件自身 DLL 完整路径 (按函数地址取本模块句柄, 不增引用计数)
static std::wstring selfDllPath() {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&selfDllPath, &m))
        return L"";
    return modulePathOf(m);
}

static std::wstring parentDirOf(const std::wstring& p) {
    size_t pos = p.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"" : p.substr(0, pos);
}

// 本地化类型显示名 (镜像主工程 getProgIdTypeName: 中文 UI "PDF 文件", 其他 "PDF File")
static std::wstring typeDisplayName() {
    return (PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE)
               ? L"PDF \u6587\u4ef6"
               : L"PDF File";
}

// ---------- 跨进程关联写入串行化 (镜像主工程 assocLockAcquire/AssocBatchLock) ----------
// 固定名互斥 Local\FccAssocSerialize 与 fcc 安装流程共用; 并发批量写 FileExts 时
// Explorer 关联监视器会把"正在写"的项自愈回系统默认 → 写入方串行避免撞车。
// 有界等待 + 泵消息; 超时降级无锁直跑 (宁可短暂并发不卡死插件加载)。
static HANDLE assocLockAcquire(DWORD timeoutMs) {
    HANDLE h = CreateMutexW(nullptr, FALSE, L"Local\\FccAssocSerialize");
    if (!h) return nullptr;
    DWORD start = GetTickCount();
    for (;;) {
        // WM_QUIT 挂起时不泵其余消息 (防退出重入), 否则泵空消息保 GUI 线程不失响应
        MSG probe;
        if (!PeekMessageW(&probe, nullptr, WM_QUIT, WM_QUIT, PM_NOREMOVE)) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        DWORD waited = GetTickCount() - start;
        DWORD remain = (waited >= timeoutMs) ? 0 : (timeoutMs - waited);
        DWORD r = MsgWaitForMultipleObjects(1, &h, FALSE, remain, QS_ALLINPUT);
        if (r == WAIT_OBJECT_0 || r == WAIT_ABANDONED) return h;
        if (r == WAIT_TIMEOUT) {
            CloseHandle(h);
            return nullptr;
        }
    }
}

struct AssocLock {
    HANDLE h = nullptr;
    explicit AssocLock(DWORD timeoutMs = 2000) : h(assocLockAcquire(timeoutMs)) {}
    ~AssocLock() {
        if (h) {
            ReleaseMutex(h);
            CloseHandle(h);
        }
    }
    AssocLock(const AssocLock&) = delete;
    AssocLock& operator=(const AssocLock&) = delete;
    bool held() const { return h != nullptr; }
};

// ---------- 注册表写入 (镜像主工程 regSetString/regSetStringIfChanged) ----------
// 返回: 1=已写入(值有变化), 0=已一致(幂等跳过), -1=失败
static int regSetStrIfChanged(HKEY root, const wchar_t* path, const wchar_t* name,
                              const wchar_t* data) {
    HKEY k = nullptr;
    LONG r = RegCreateKeyExW(root, path, 0, nullptr, 0, KEY_READ | KEY_SET_VALUE,
                             nullptr, &k, nullptr);
    if (r != ERROR_SUCCESS) return -1;
    wchar_t cur[512] = {};
    DWORD len = sizeof(cur);
    DWORD type = 0;
    LONG q = RegQueryValueExW(k, name, nullptr, &type,
                              reinterpret_cast<BYTE*>(cur), &len);
    cur[511] = 0;  // 防御: 注册表字符串可能无 NUL 结尾
    int res;
    if (q == ERROR_SUCCESS && type == REG_SZ && wcscmp(cur, data) == 0) {
        res = 0;
    } else {
        LONG s = RegSetValueExW(k, name, 0, REG_SZ,
                                reinterpret_cast<const BYTE*>(data),
                                static_cast<DWORD>((wcslen(data) + 1) * sizeof(wchar_t)));
        res = (s == ERROR_SUCCESS) ? 1 : -1;
    }
    RegCloseKey(k);
    return res;
}

// OpenWithProgids: REG_NONE 无数据 (与主工程 addToOpenWithProgids/PotPlayer/Windows 自身
// 一致, 幂等只加不重写, 与他人残留值共存不删除)。
// 两处位置 (#2934 补 Classes 缺口, 风主报告 #14884):
//   ① FileExts\.<ext>\OpenWithProgids — 每用户"打开方式"列表 (主工程唯一写法,
//      注意主工程 getOpenWithProgidsPath = FileExts\.<ext>\OpenWithProgids 带前导点)
//   ② Software\Classes\.<ext>\OpenWithProgids — HKCR 合并视图可见的系统文档位置,
//      Windows 自身/竞品残留(如 MSEdgePDF/QuarkHTM.pdf)均在此; 仅写 HKCU 不写
//      HKLM — 与主工程同原则(HKLM 需管理员才能删, 用户不可控)
// 返回: 1=已写入(任一处), 0=均已存在, -1=失败(任一处)
static int regAddOpenWithProgidsAt(HKEY root, const std::wstring& path,
                                   const wchar_t* progId) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(root, path.c_str(), 0, nullptr, 0,
                        KEY_READ | KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return -1;
    DWORD type = 0;
    bool exists = RegQueryValueExW(k, progId, nullptr, &type, nullptr, nullptr) ==
                  ERROR_SUCCESS;
    int res = 0;
    if (!exists) {
        LONG s = RegSetValueExW(k, progId, 0, REG_NONE, nullptr, 0);
        res = (s == ERROR_SUCCESS) ? 1 : -1;
    }
    RegCloseKey(k);
    return res;
}

static int regAddOpenWithProgids(const wchar_t* extNoDot, const wchar_t* progId) {
    const std::wstring fileExts =
        std::wstring(L"Software\\Microsoft\\Windows\\CurrentVersion\\"
                     L"Explorer\\FileExts\\.") +
        extNoDot + L"\\OpenWithProgids";
    int r1 = regAddOpenWithProgidsAt(HKEY_CURRENT_USER, fileExts, progId);
    const std::wstring classes =
        std::wstring(L"Software\\Classes\\.") + extNoDot + L"\\OpenWithProgids";
    int r2 = regAddOpenWithProgidsAt(HKEY_CURRENT_USER, classes, progId);
    if (r1 < 0 || r2 < 0) return -1;
    return (r1 > 0 || r2 > 0) ? 1 : 0;
}

// 查 HKLM 是否已有 FccThumb COM 服务器注册 (主工程 regsvr32 提升注册的地盘)
static bool readHklmClsidServer(std::wstring& outPath) {
    std::wstring key = std::wstring(L"Software\\Classes\\CLSID\\") + kThumbClsid +
                       L"\\InprocServer32";
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key.c_str(), 0, KEY_QUERY_VALUE, &k) !=
        ERROR_SUCCESS)
        return false;
    wchar_t buf[1024] = {};
    DWORD len = sizeof(buf);
    DWORD type = 0;
    bool ok = RegQueryValueExW(k, nullptr, nullptr, &type,
                               reinterpret_cast<BYTE*>(buf), &len) == ERROR_SUCCESS &&
              type == REG_SZ;
    RegCloseKey(k);
    if (ok) {
        buf[1023] = 0;
        outPath = buf;
    }
    return ok;
}

// 汇总一个步骤的三态结果: 记日志 + 累计 dirty/fail
static void stepResult(const char* name, int r, bool& dirty, bool& anyFail) {
    if (r == 1) {
        dirty = true;
    } else if (r < 0) {
        anyFail = true;
        sysLog("%s: FAILED (err=%lu)", name, GetLastError());
    }
}

// ============================================================================
// 入口: 插件 init/register_format 成功后调用。失败安全 — 任何异常/错误只记日志。
// (#2940) 返回 false 仅当 kill-switch 生效或整体异常中止(调用方据此跳过
// 后续系统默认关联声明); 正常执行(含个别步骤失败)返回 true。
// ============================================================================
static bool registerSystemIntegrationImpl();

bool registerSystemIntegration(const FccHostApi* host) {
    s_host = host;
    bool performed = false;
    try {
        performed = registerSystemIntegrationImpl();
    } catch (...) {
        sysLog("system integration aborted by unexpected exception (plugin load NOT affected)");
        performed = false;
    }
    s_host = nullptr;
    return performed;
}

// 返回 false 仅当 kill-switch 生效(整体未执行) — 调用方据此跳过后续系统
// 默认关联声明; 正常执行(含个别步骤失败)返回 true。
static bool registerSystemIntegrationImpl() {
    // ---- 0. 排障/测试 kill-switch ----
    char v[16] = {};
    if (GetEnvironmentVariableA("FCC_PDF_SYSREG_DISABLE", v, sizeof(v)) > 0 && v[0] != '0') {
        sysLog("kill-switch FCC_PDF_SYSREG_DISABLE active — skip system integration");
        return false;
    }

    // ---- 1. 路径运行时推导 ----
    const std::wstring exePath = hostExePath();  // 宿主 fcc.exe (GetModuleFileName(NULL))
    if (exePath.empty()) {
        sysLog("GetModuleFileName(host) failed (err=%lu) — skip", GetLastError());
        return false;
    }
    const std::wstring selfPath = selfDllPath();
    const std::wstring exeDir = parentDirOf(exePath);
    const std::wstring thumbDll = exeDir + L"\\FccThumb.dll";  // 主工程约定: exe 同目录
    const bool thumbDllExists =
        GetFileAttributesW(thumbDll.c_str()) != INVALID_FILE_ATTRIBUTES;
    sysLog("system integration begin: host=%s", toUtf8(exePath).c_str());
    sysLog("plugin dll=%s", toUtf8(selfPath).c_str());
    sysLog("FccThumb.dll=%s (%s)", toUtf8(thumbDll).c_str(),
           thumbDllExists ? "found" : "MISSING");

    const std::wstring extDot = std::wstring(L".") + kExtNoDot;   // ".pdf"
    const std::wstring progId = kProgId;                          // "fcc.pdf"
    const std::wstring typeName = typeDisplayName();              // "PDF 文件"/"PDF File"
    const std::wstring openCmd = L"\"" + exePath + L"\" \"%1\"";  // 主工程 command 同格式
    const std::wstring iconRef = exePath + L",0";

    // ---- 2. 跨进程串行化 (与主工程安装流程共用 Local\FccAssocSerialize) ----
    AssocLock assocLock(2000);
    if (!assocLock.held())
        sysLog("assoc serialize lock not acquired (contended) — proceed without lock");

    bool dirty = false;   // 本次加载是否实际改写了注册表 (决定是否广播)
    bool anyFail = false;

    // ---- 3. 文件类型注册 (仅 HKCU, 键结构镜像主工程 writeProgIdTree) ----
    // ① ProgID 键树: Software\Classes\fcc.pdf
    //    默认值=类型名 / DefaultIcon="exe,0" / shell="" / shell\open="" /
    //    shell\open\command="exe \"%1\""  (全部 REG_SZ, 与主工程逐键一致)
    {
        const std::wstring base = L"Software\\Classes\\" + progId;
        stepResult("ProgID key tree", regSetStrIfChanged(HKEY_CURRENT_USER, base.c_str(), nullptr,
                                                         typeName.c_str()),
                   dirty, anyFail);
        stepResult("ProgID\\DefaultIcon",
                   regSetStrIfChanged(HKEY_CURRENT_USER, (base + L"\\DefaultIcon").c_str(), nullptr,
                                      iconRef.c_str()),
                   dirty, anyFail);
        stepResult("ProgID\\shell",
                   regSetStrIfChanged(HKEY_CURRENT_USER, (base + L"\\shell").c_str(), nullptr, L""),
                   dirty, anyFail);
        stepResult("ProgID\\shell\\open",
                   regSetStrIfChanged(HKEY_CURRENT_USER, (base + L"\\shell\\open").c_str(), nullptr,
                                      L""),
                   dirty, anyFail);
        stepResult("ProgID\\shell\\open\\command",
                   regSetStrIfChanged(HKEY_CURRENT_USER, (base + L"\\shell\\open\\command").c_str(),
                                      nullptr, openCmd.c_str()),
                   dirty, anyFail);
    }
    // ② .pdf 默认值 = fcc.pdf (值级覆盖 — 只写默认值, 保留 .pdf\shellex 等既有子键,
    //    与主工程 addShellExtensionInfoHKEY 第2步完全一致; UserChoice 由 Windows
    //    权威裁决, 不写不抢用户默认应用)
    stepResult(".pdf default value",
               regSetStrIfChanged(HKEY_CURRENT_USER, (L"Software\\Classes\\" + extDot).c_str(),
                                  nullptr, progId.c_str()),
               dirty, anyFail);
    // ③ OpenWithProgids 加 fcc.pdf (进"打开方式"列表, REG_NONE 无数据; FileExts +
    //    HKCU Classes 两处 — #2934 补 Classes 位置)
    stepResult("OpenWithProgids",
               regAddOpenWithProgids(kExtNoDot, kProgId), dirty, anyFail);

    // ---- 4. 系统缩略图: .pdf shellex 挂 FccThumb 现有 CLSID ----
    // 镜像 DllRegisterServer 每扩展名 4 键 (双契约键都注册, 缺任一 shell 走别的出图
    // 路径; 键值只是 CLSID 串, 无路径 → 无条件写, 幂等):
    //   .pdf\shellex\{E357FCCD|BB2E617C} + SystemFileAssociations\.pdf\ShellEx\{...}
    {
        const std::wstring shellex = L"Software\\Classes\\" + extDot + L"\\shellex\\";
        const std::wstring sfa =
            L"Software\\Classes\\SystemFileAssociations\\" + extDot + L"\\ShellEx\\";
        stepResult(".pdf\\shellex\\IThumbnailProvider",
                   regSetStrIfChanged(HKEY_CURRENT_USER, (shellex + kThumbProviderKey).c_str(),
                                      nullptr, kThumbClsid),
                   dirty, anyFail);
        stepResult(".pdf\\shellex\\IExtractImage",
                   regSetStrIfChanged(HKEY_CURRENT_USER, (shellex + kExtractImageKey).c_str(),
                                      nullptr, kThumbClsid),
                   dirty, anyFail);
        stepResult("SystemFileAssociations\\ShellEx\\IThumbnailProvider",
                   regSetStrIfChanged(HKEY_CURRENT_USER, (sfa + kThumbProviderKey).c_str(), nullptr,
                                      kThumbClsid),
                   dirty, anyFail);
        stepResult("SystemFileAssociations\\ShellEx\\IExtractImage",
                   regSetStrIfChanged(HKEY_CURRENT_USER, (sfa + kExtractImageKey).c_str(), nullptr,
                                      kThumbClsid),
                   dirty, anyFail);
    }

    // ---- 5. COM 服务器 (InprocServer32): 复用主工程 FccThumb.dll, 不新建 ----
    // HKLM 已注册(主工程 regsvr32 提升注册的地盘) → 只核对路径并让路, 绝不写 HKCU
    // 影子键遮蔽机器级注册; HKLM 没有 → 按主工程 hklm=false 回退路径写 HKCU。
    {
        std::wstring hklmServer;
        if (readHklmClsidServer(hklmServer)) {
            sysLog("FccThumb COM server registered in HKLM: %s%s",
                   toUtf8(hklmServer).c_str(),
                   (_wcsicmp(hklmServer.c_str(), thumbDll.c_str()) == 0)
                       ? " (matches derived path)"
                       : " (DIFFERS from derived path — refresh needs fcc elevated "
                         "thumb-ext registration)");
        } else if (!thumbDllExists) {
            sysLog("FccThumb.dll not found and no HKLM COM registration — skip CLSID "
                   "write (shellex keys remain, effective once FccThumb is deployed)");
        } else {
            const std::wstring clsidKey =
                std::wstring(L"Software\\Classes\\CLSID\\") + kThumbClsid;
            bool clsidDirty = false;
            stepResult("CLSID key",
                       regSetStrIfChanged(HKEY_CURRENT_USER, clsidKey.c_str(), nullptr,
                                          kThumbFriendlyName),
                       clsidDirty, anyFail);
            stepResult("CLSID\\InprocServer32",
                       regSetStrIfChanged(
                           HKEY_CURRENT_USER, (clsidKey + L"\\InprocServer32").c_str(), nullptr,
                           thumbDll.c_str()),
                       clsidDirty, anyFail);
            stepResult("CLSID\\InprocServer32\\ThreadingModel",
                       regSetStrIfChanged(HKEY_CURRENT_USER, (clsidKey + L"\\InprocServer32").c_str(),
                                          L"ThreadingModel", L"Apartment"),
                       clsidDirty, anyFail);
            // Approved 列表 (best-effort, 镜像 DllRegisterServer hklm=false 路径)
            stepResult("ShellExtensions Approved",
                       regSetStrIfChanged(HKEY_CURRENT_USER,
                                          L"Software\\Microsoft\\Windows\\"
                                          L"CurrentVersion\\Shell Extensions\\Approved",
                                          kThumbClsid, kThumbFriendlyName),
                       clsidDirty, anyFail);
            if (clsidDirty) dirty = true;
            sysLog("FccThumb COM server written to HKCU: %s "
                   "(per-user; Win11 24H2 may require HKLM via fcc elevated "
                   "thumb-ext registration)",
                   toUtf8(thumbDll).c_str());
        }
    }

    // ---- 6. 广播关联变更 (有实际写入才广播; 镜像主工程 notifyShell) ----
    if (dirty) {
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        sysLog("registry updated — SHChangeNotify(SHCNE_ASSOCCHANGED) sent");
    } else {
        sysLog("registry already up-to-date — no SHChangeNotify (idempotent load)");
    }

    sysLog("system integration done: file-type %s, thumbnail shellex %s%s",
           anyFail ? "INCOMPLETE" : "OK", anyFail ? "INCOMPLETE" : "OK",
           assocLock.held() ? "" : " (lockless)");
    if (anyFail)
        sysLog("some steps failed — see [pdf-sys] FAILED lines above (plugin load "
               "NOT affected)");
    return true;
}

}  // namespace pdfsys

#endif  // _WIN32
