// pdf_paths.h — 插件统一 i18n 路径转换(#2970 根因修复)
// 插件以 /MT 静态 CRT 构建, 其 locale=C 独立于宿主 setlocale(..., ".UTF-8"):
//   - fs::path(窄 string) 构造: MSVC 逐字节零扩展, UTF-8 路径 → 坏 wchar;
//   - fs::path::string(): 宽→窄按 C locale, 非 ASCII stem 抛 STL runtime_error
//     ("No mapping for the Unicode character exists ...") → 异常跨 DLL 崩溃宿主。
// 全插件路径转换唯一入口(禁散落手工 MB2WC / 手写解码 / 窄 fopen):
//   std::filesystem::path p = pdfpaths::pdfFsPathFromUtf8(u8);
//   std::string u8 = pdfpaths::pdfFsPathToUtf8(p);
//   std::wstring w   = pdfpaths::pdfWideFromUtf8(u8);  // _wfopen 专用
// 转换失败(空输入)安全返回空值, 调用方判 empty。
#pragma once
#include <filesystem>
#include <string>
#ifdef _WIN32
#include <windows.h>
#endif

namespace pdfpaths {

// UTF-8 → std::wstring(_WIN32: MultiByteToWideChar CP_UTF8; 非 Win 逐字节)
inline std::wstring pdfWideFromUtf8(const std::string& u8) {
#ifdef _WIN32
    if (u8.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), (int)u8.size() + 1,
                                nullptr, 0);
    if (n <= 1) return {};
    std::wstring w((size_t)n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), (int)u8.size() + 1, &w[0], n);
    return w;
#else
    return std::wstring(u8.begin(), u8.end());
#endif
}

// UTF-8 → fs::path(转换失败安全返回空 path)
inline std::filesystem::path pdfFsPathFromUtf8(const std::string& u8) {
#ifdef _WIN32
    return std::filesystem::path(pdfWideFromUtf8(u8));
#else
    return std::filesystem::path(u8);
#endif
}

// std::wstring → UTF-8(_WIN32: WideCharToMultiByte CP_UTF8; 非 Win 逐字节截断)
inline std::string pdfUtf8FromWide(const std::wstring& w) {
#ifdef _WIN32
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n,
                        nullptr, nullptr);
    return s;
#else
    std::string s;
    for (wchar_t c : w) s += (char)(c < 0x100 ? c : '?');
    return s;
#endif
}

// fs::path → UTF-8(_WIN32: WideCharToMultiByte CP_UTF8; 非 Win p.string())
inline std::string pdfFsPathToUtf8(const std::filesystem::path& p) {
#ifdef _WIN32
    return pdfUtf8FromWide(p.wstring());
#else
    return p.string();
#endif
}

} // namespace pdfpaths
