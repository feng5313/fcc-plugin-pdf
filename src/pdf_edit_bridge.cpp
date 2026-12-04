// pdf_edit_bridge.cpp — v47 编辑桥实现(#2960 懒加载)
// makeEditProject 后缀协议(sourcePath = "物理路径" + 可选 "#token"):
//   无后缀 / "#pN"      → extractPdfLazy: **仅**入口页图层对象 + 入口页背景落盘
//                          工程(.fcc_cache/<stem>.fcc); metadata 仍含全页几何
//                          pdf_pages(供宿主列页行/写回定位)。已存在含多页图层的
//                          工程(旧全量或增量合并过) → 不重提取, 直返既有路径。
//   "#pgN"              → extractPdfPageFragment: 该页全部图层对象(不含背景) →
//                          片段 .fcc_cache/<stem>_pgN.fcc(canvas=主工程画布,
//                          bottom-up); 该页写回基线并入主工程 sidecar; 幂等缓存。
//   "#thN[:maxDim]"     → 单页缩略图 PNG(.fcc_cache/<stem>_pN_th<maxDim>.png)。
//   "#bg<N>"/"#bgnt<N>"/"#bgrm<N>:<csv>" → 惰性背景 PNG(#2952 语义不变)。
//   "#bs<N>:<keepCsv>[@M]" → (#2966) 分层stratum PNG: 只渲染该页顶层对象序∈
//                          csv 的对象到透明底画布(主工程画布基准)PNG(.fcc_cache/
//                          <stem>_pN_bs<keep签名>_c<canvasWxH|auto>[_d<M>].png,
//                          #3010 渲染基准并入缓存键); keepCsv 序号与 #bgrm
//                          rmObjs/提取侧 objIndex 同源; 供宿主逐对象像素分层。
// saveBackToSource: writebackFccToPdf(工程 metadata 定源/模式; 按图层 page 分发回各页)
#include "pdf_edit_bridge.h"
#include "pdf_vector_extract.h"
#include "pdf_vec_internal.h"
#include "pdf_text_extract.h"   // (#2995) kExtractRev 提取代际
#include "pdf_writeback.h"
#include "pdf_pdfium_engine.h"
#include "pdf_paths.h"
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>
#include <mutex>
#include <map>
#include <future>
#include <functional>
#include <algorithm>
#include <filesystem>
#ifdef _WIN32
#include <windows.h>
#endif

namespace pdfbridge {

// (#2971) 大锁 s_bridgeMutex 废除: 仅剩 setCurrentPage/currentPage 的
// s_curPage 小临界区(下方独立锁); makeEditProject 各分支(#bs/#bg/#pgN/#thN/
// 主工程)并发安全 — 渲染经 pdfengine worker 池, 落盘各写独立路径,
// sidecar 并发写由 s_sidecarMutex 串行, 同 key 并发请求由 singleflight 去重。
static std::mutex s_bridgeMutex;
static std::mutex s_sidecarMutex;   // (#2971) 主工程 sidecar 读改写串行(#pgN 并发)
static int s_curPage = 0;

// (#2971) singleflight: 并发同 key 请求去重(先到者执行 fn, 后到者等结果拿同
// 一路径串)。key=输出文件路径; fn 返回路径串(""=失败, 失败不缓存允许重试)。
// 磁盘幂等缓存兜底后续同请求(命中=只解码不重渲)。
static std::string singleflightRun(const std::string& key,
                                   const std::function<std::string()>& fn) {
    static std::mutex s_flMutex;
    static std::map<std::string, std::shared_future<std::string>> s_flights;
    std::shared_future<std::string> fut;
    std::shared_ptr<std::promise<std::string>> pr;
    {
        std::lock_guard<std::mutex> lk(s_flMutex);
        auto it = s_flights.find(key);
        if (it != s_flights.end()) {
            fut = it->second;   // follower: 等 leader 结果
        } else {
            pr = std::make_shared<std::promise<std::string>>();
            fut = pr->get_future().share();
            s_flights.emplace(key, fut);   // leader
        }
    }
    if (!pr) return fut.get();   // follower
    const std::string r = fn();   // leader 锁外执行(渲染+落盘)
    pr->set_value(r);
    {
        std::lock_guard<std::mutex> lk(s_flMutex);
        s_flights.erase(key);   // 完成摘除(成功失败都摘; 失败不缓存)
    }
    return r;
}

void setCurrentPage(int page) {
    std::lock_guard<std::mutex> lk(s_bridgeMutex);
    s_curPage = page;
}
int currentPage() {
    std::lock_guard<std::mutex> lk(s_bridgeMutex);
    return s_curPage;
}

// 静态结果缓冲(宿主立即拷贝; 锁保护串行调用)
// 每线程独立缓冲: 宿主对返回指针做 strdup 拷贝, 但拷贝发生在本函数返回(锁已
// 释放)之后 — 静态共享缓冲会被并发调用的入口清空踩空(#2961: #bgN 与 #pgN
// 并发时, 后来者入口置空 → 前者宿主 strdup 到空串=返回"非null但空" → 收割
// 判失败)。thread_local 使各线程读写各自缓冲, 消除窗口。
static thread_local char s_projectBuf[1024];

// (#15007) 编辑画布 DPI 与看图渲染 kDecodeDpi(150) 统一: 画布像素=看图位图分辨率
static constexpr double kEditDpi = 150.0;
static constexpr int kThumbDefaultMaxDim = 256;

// 结果路径写入静态缓冲(超长 = 失败)
static const char* setBuf(const std::string& p) {
    if (p.size() >= sizeof s_projectBuf) return nullptr;
    strncpy(s_projectBuf, p.c_str(), sizeof s_projectBuf - 1);
    s_projectBuf[sizeof s_projectBuf - 1] = '\0';
    return s_projectBuf;
}

// 写文件(UTF-8 路径转宽; 失败=false)
static bool writeFileLocal(const std::filesystem::path& p, const std::string& data) {
#ifdef _WIN32
    std::wstring wp = p.wstring();
    FILE* f = _wfopen(wp.c_str(), L"wb");
#else
    FILE* f = fopen(p.string().c_str(), "wb");
#endif
    if (!f) return false;
    size_t wn = fwrite(data.data(), 1, data.size(), f);
    fclose(f);
    return wn == data.size();
}

// 缓存目录: <源目录>/.fcc_cache(不可写 → %TEMP% 回退; ok=false 表示两者皆不可用)
static std::filesystem::path cacheDirFor(const std::filesystem::path& src, bool* okOut) {
    std::error_code ec;
    auto dir = src.parent_path();
    auto cache = dir / ".fcc_cache";
    bool ok = std::filesystem::exists(dir, ec);
    if (ok) {
        std::filesystem::create_directories(cache, ec);
        if (ec) ok = false;
    }
    if (ok) {   // 探测: 缓存目录可写(临时文件写删)
        auto probe = cache / ".fcc_probe.tmp";
        ok = writeFileLocal(probe, "x");
        if (ok) std::filesystem::remove(probe, ec);
    }
    if (!ok) {
        auto tmp = std::filesystem::temp_directory_path(ec);
        if (ec) { if (okOut) *okOut = false; return {}; }
        cache = tmp;
    }
    if (okOut) *okOut = true;
    return cache;
}

// 主工程路径(.fcc_cache/<stem>.fcc; 缓存不可用 → %TEMP%/<stem>.fcc)
static std::filesystem::path mainProjectPathFor(const std::filesystem::path& src) {
    bool ok = false;
    auto cache = cacheDirFor(src, &ok);
    if (!ok) return {};
    // stem() 宽→窄必须走 UTF-8 转换: .string() 在 C locale 遇中文抛异常(#2970)
    return cache / pdfpaths::pdfFsPathFromUtf8(
            pdfpaths::pdfFsPathToUtf8(src.stem()) + ".fcc");
}

// 文件 mtime(取不到 → epoch, 使缓存判定偏向"过期重做")
static std::filesystem::file_time_type mtimeOf(const std::filesystem::path& p) {
    std::error_code ec;
    auto t = std::filesystem::last_write_time(p, ec);
    return ec ? std::filesystem::file_time_type{} : t;
}

// (#2995) metadata JSON 串的 pdf_extract_rev == 当前代际?(无键/旧值/解析失败
// → false, 缓存判定偏向重提取覆盖)
static bool metaRevCurrent(const std::string& meta) {
    size_t p = meta.find("\"pdf_extract_rev\"");
    if (p == std::string::npos) return false;
    size_t colon = meta.find(':', p);
    if (colon == std::string::npos) return false;
    return atoi(meta.c_str() + colon + 1) == pdftxt::kExtractRev;
}

// (#2995) .fcc 内 metadata.json 提取代际校验(STORED ZIP 条目读: pdffcc::readZipStore)
static bool fccRevCurrent(const std::filesystem::path& fcc) {
    std::string bytes;
    {
#ifdef _WIN32
        FILE* f = _wfopen(fcc.wstring().c_str(), L"rb");
#else
        FILE* f = fopen(fcc.string().c_str(), "rb");
#endif
        if (!f) return false;
        char buf[8192];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) bytes.append(buf, n);
        fclose(f);
    }
    std::string meta;
    if (!pdffcc::readZipStore(bytes, "metadata.json", meta)) return false;
    return metaRevCurrent(meta);
}

// (#2983-R11) 剥尾部 "@<digits>" 分辨率档段: "bs4:1,3@600" → body="bs4:1,3",
// outM=600(目标渲染长边像素, 矢量重光栅化保清晰)。返回 false = @后非纯数字
// 或 @0(无效档) → 整串按物理路径处理; 无 @段返回 true 且 outM=0(默认行为)。
static bool splitResTag(const std::string& t, std::string& body, int& outM) {
    body = t;
    outM = 0;
    auto at = body.rfind('@');
    if (at == std::string::npos) return true;
    std::string ds = body.substr(at + 1);
    if (ds.empty() || ds.find_first_not_of("0123456789") != std::string::npos)
        return false;
    outM = atoi(ds.c_str());
    body.resize(at);
    return outM > 0;
}

// 已知后缀形态: bg*[@N] | pg<数字> | th<数字>[:<数字>][@N] | bs<数字>[:<csv>][@N]
//               | p<数字> | <数字>   (@N=可选分辨率档段, #2983-R11)
static bool isSuffixToken(const std::string& t0) {
    std::string t;
    int resDim = 0;
    if (!splitResTag(t0, t, resDim)) return false;
    if (t.empty()) return false;
    if (t.rfind("bg", 0) == 0) return true;
    if (t.rfind("pg", 0) == 0)
        return t.size() > 2 && t.find_first_not_of("0123456789", 2) == std::string::npos;
    if (t.rfind("th", 0) == 0) {
        size_t colon = t.find(':', 2);
        if (colon == std::string::npos)
            return t.size() > 2 && t.find_first_not_of("0123456789", 2) == std::string::npos;
        return t.find_first_not_of("0123456789", 2) == colon &&
               colon + 1 < t.size() &&
               t.find_first_not_of("0123456789", colon + 1) == std::string::npos;
    }
    if (t.rfind("bs", 0) == 0) {   // (#2966) bs<页号>[:<keepCsv>] — csv 纯数字项
        auto digits = [&](size_t from, size_t to) -> bool {   // [from,to) 非空全数字
            if (from >= to || to > t.size()) return false;
            for (size_t i = from; i < to; i++)
                if (t[i] < '0' || t[i] > '9') return false;
            return true;
        };
        size_t colon = t.find(':', 2);
        size_t numEnd = (colon == std::string::npos) ? t.size() : colon;
        if (!digits(2, numEnd)) return false;
        if (colon == std::string::npos) return true;   // 无csv(#bsN): 分派中明确拒绝
        size_t q = colon + 1;
        if (q >= t.size()) return true;   // "bsN:" 空集合法(#2955 宿主语义: 全透明层)
        for (;;) {   // 逐项校验(空项/",,"/尾逗号/非数字 → false)
            size_t comma = t.find(',', q);
            size_t end = (comma == std::string::npos) ? t.size() : comma;
            if (!digits(q, end)) return false;
            if (comma == std::string::npos) return true;
            q = comma + 1;
        }
    }
    size_t i = (t[0] == 'p') ? 1 : 0;
    return i < t.size() && t.find_first_not_of("0123456789", i) == std::string::npos;
}

// (#2983-R11) 页长边 pt(分辨率档换算基准; engine 常驻 doc 结构访问, 不渲染)
static double pageLongSidePt(const std::string& realPath, int page) {
    return pdfengine::runWithDoc(
        realPath, pdfengine::DocUse::Clean, [&](FPDF_DOCUMENT doc) -> double {
            FPDF_PAGE pg = FPDF_LoadPage(doc, page);
            pdfengine::statAddPageLoad();
            if (!pg) return 0.0;
            const double w = FPDF_GetPageWidth(pg);
            const double h = FPDF_GetPageHeight(pg);
            FPDF_ClosePage(pg);
            return w > h ? w : h;
        });
}

// JSON 路径串(反斜杠 → 正斜杠, 免转义)
static std::string jsonPath(const std::string& p) {
    std::string s = p;
    for (auto& c : s) if (c == '\\') c = '/';
    return s;
}

// (#2966) "#bs<N>:<keepCsv>[@<M>]": 分层stratum渲染 — 只渲染该页顶层对象序∈
// keepCsv 的对象到**透明底**画布尺寸 PNG(其余对象全删), 供宿主把页面拆成与内部
// 对象一一对应的像素层(stratum 叠加 = 与看图一致)。keepCsv 空("#bsN:")=全透明
// 层(#2955 宿主语义: 该层无未偏离对象)。画布基准 = 主工程画布(与 #pgN 同口径;
// 无主工程 → 0 = 该页自身画布兜底)。缓存名含 keep 集合签名(排序去重后
// FNV-1a, 集合语义 "1,3"与"3,1"同缓存); 幂等同 #bg(产物 ≥ 源 mtime)。
// (#3010) 缓存名并入渲染基准: _c<canvasWxH>(主工程画布) / _auto(无主工程
// 页pt兜底, 与 #bg/看图同口径) — 键不含基准时, 工程 canvas 变化(入口页/
// 提取代际)后旧基准缓存(mtime≥源即命中)被新基准请求命中, 返回错误尺寸像素 →
// 宿主 resizeRgbaBilinear 非等比收割 = 编辑整页变形(与看图不一致) + 挖洞掩码
// (画布基准)与旧墨错位 = 编辑重影。主工程 canvas 读取提前到键计算之前;
// 未建/读取失败 → auto 不静默(stderr 各打一行)。
// (#2983-R11) @M 分辨率档: 目标渲染长边 M 像素 — 基准画布(主工程画布; 无主
// 工程 → 页pt@kEditDpi)等比缩放(f=M/基准长边), 矢量重光栅化放大保清晰。
// 缓存名追加 _d<M> 段(基准段之后): 不同分辨率独立缓存, 防低清缓存命中高分辨率
// 请求返回模糊层; 基准并入 @档键(基准变 → f=M/基准长边变 → 产物不同必须分
// 缓存)。M 钳制 ≤ kMaxRenderDim(与看图 kMaxPixels 同口径)。
// (#2971) 渲染经 pdfengine(Clean: 删对象仅内存态) + singleflight
// 并发同请求去重 + 渲染计数上报(免重复渲染审计: 命中=只解码不重渲)。
static constexpr int kMaxRenderDim = 8192;   // 单边像素上限(防 FPDFBitmap 超限)
static const char* serveStratum(const std::string& realPath, int page,
                                const std::vector<int>& keep, int targetDim) {
    if (realPath.empty() || page < 0) return nullptr;   // keep 空集=全透明层(合法)
    if (targetDim > kMaxRenderDim) targetDim = kMaxRenderDim;
    std::filesystem::path src = pdfpaths::pdfFsPathFromUtf8(realPath);
    bool okDir = false;
    auto cache = cacheDirFor(src, &okDir);
    if (!okDir) return nullptr;
    // keep 签名: 排序去重后哈希(_rm 同口径 FNV; 顺序无关; 空集=基础常量哈希)
    std::vector<int> sk(keep);
    std::sort(sk.begin(), sk.end());
    sk.erase(std::unique(sk.begin(), sk.end()), sk.end());
    uint64_t h = 14695986419422450485ULL;
    for (int v : sk) { h ^= (uint64_t)(unsigned)v; h *= 1099511628211ULL; }
    // (#3010) 渲染基准 = 主工程画布, 提前到缓存键之前读取(与 #pgN 同口径) —
    // 基准并入缓存名(见上方接口注释)。projMain 与 mainProjectPathFor 同口径
    // (同一 cacheDirFor 输入 → 同路径, 免二次探测)。
    int canvasW = 0, canvasH = 0;
    {
        auto projMain = cache / pdfpaths::pdfFsPathFromUtf8(
                pdfpaths::pdfFsPathToUtf8(src.stem()) + ".fcc");
        const std::string projU8 = pdfpaths::pdfFsPathToUtf8(projMain);
        std::error_code ec;
        if (!std::filesystem::exists(projMain, ec)) {
            fprintf(stderr, "[pdf-bridge] #bs%d 主工程未建(auto基准): %s\n",
                    page, projU8.c_str());
        } else {
            pdffcc::FccProjectIn in;
            if (!pdffcc::loadFccProjectCurves(projU8, in) ||
                    in.canvasW <= 0 || in.canvasH <= 0) {
                fprintf(stderr, "[pdf-bridge] #bs%d 主工程读取失败(canvas=%dx%d, "
                                "auto基准): %s\n",
                        page, in.canvasW, in.canvasH, projU8.c_str());
            } else {
                canvasW = in.canvasW;
                canvasH = in.canvasH;
            }
        }
    }
    // (#3010) 缓存名并入渲染基准: _c<W>x<H>(主工程画布) / _auto(页pt兜底);
    // @M 档基准段在前(_d 之前, 同需求键位): 基准变 → f=M/基准长边变 → 产物
    // 不同必须分缓存
    char baseTag[28];
    if (canvasW > 0 && canvasH > 0)
        snprintf(baseTag, sizeof baseTag, "_c%dx%d", canvasW, canvasH);
    else
        snprintf(baseTag, sizeof baseTag, "_auto");
    char tag[64];
    if (targetDim > 0)
        snprintf(tag, sizeof tag, "_bs%llx%s_d%d.png", (unsigned long long)h,
                 baseTag, targetDim);
    else
        snprintf(tag, sizeof tag, "_bs%llx%s.png", (unsigned long long)h, baseTag);
    auto out = cache / pdfpaths::pdfFsPathFromUtf8(
            pdfpaths::pdfFsPathToUtf8(src.stem()) + "_p" + std::to_string(page) + tag);
    const std::string outU8 = pdfpaths::pdfFsPathToUtf8(out);
    const std::string r = singleflightRun(outU8, [&]() -> std::string {
        // 幂等缓存(同 #bg 口径: 产物代际 ≥ 源文件代际即命中, 不重渲染)
        if (std::filesystem::exists(out) && mtimeOf(out) >= mtimeOf(src)) {
            pdfengine::statAddDiskCache(true);
            pdfengine::statLog("bs-cache-hit");
            fprintf(stderr, "[pdf-bridge] #bs%d 命中缓存: %s\n", page, outU8.c_str());
            return outU8;
        }
        pdfengine::statAddDiskCache(false);
        // 画布基准(#3010 已提前到键计算之前读取): canvasW/H>0 = 主工程画布
        // (宿主逐层铺同一画布, 尺寸不一致会错位); 0 = renderPageStratum 内取
        // 该页自身画布兜底(与 #pgN 兜底一致, 与 #bg/看图同口径)
        // (#2983-R11) 目标档: 基准画布等比缩放到长边 targetDim(renderDpi 同倍
        // 缩放, 无主工程时 pw/ph 兜底也落到目标档; canvas>0 时尺寸由 canvas 决定)
        double renderDpi = kEditDpi;
        if (targetDim > 0) {
            double baseLong = 0;
            if (canvasW > 0 && canvasH > 0) {
                baseLong = (double)std::max(canvasW, canvasH);
            } else {
                baseLong = pageLongSidePt(realPath, page) * kEditDpi / 72.0;
            }
            if (baseLong <= 0) {
                fprintf(stderr, "[pdf-bridge] #bs%d 基准尺寸不可得, 拒绝@%d: %s\n",
                        page, targetDim, realPath.c_str());
                return {};
            }
            const double f = (double)targetDim / baseLong;
            renderDpi = kEditDpi * f;
            if (canvasW > 0 && canvasH > 0) {
                canvasW = (int)(canvasW * f + 0.5);
                canvasH = (int)(canvasH * f + 0.5);
                if (canvasW < 1) canvasW = 1;
                if (canvasH < 1) canvasH = 1;
            }
        }
        pdfvec::PageBg st;
        if (!pdfvec::renderPageStratum(realPath, page, sk, canvasW, canvasH, renderDpi, st)) {
            fprintf(stderr, "[pdf-bridge] #bs%d stratum渲染失败: %s keep=%d\n",
                    page, realPath.c_str(), (int)sk.size());
            return {};
        }
        std::string png = pdffcc::encodePngRgba(st.rgba, st.w, st.h);
        if (png.empty()) {
            fprintf(stderr, "[pdf-bridge] #bs PNG编码空: p%d %dx%d rgba=%zu\n",
                    page, st.w, st.h, st.rgba.size());
            return {};
        }
        pdfengine::statAddPng(png.size());
        if (!writeFileLocal(out, png)) {
            fprintf(stderr, "[pdf-bridge] #bs 落盘失败: %s (%zu bytes)\n",
                    outU8.c_str(), png.size());
            return {};
        }
        pdfengine::statLog("bs-render");
        if (targetDim > 0)
            fprintf(stderr, "[pdf-bridge] #bs%d stratum: %s (%dx%d keep=%d @%d)\n",
                    page, outU8.c_str(), st.w, st.h, (int)sk.size(), targetDim);
        else
            fprintf(stderr, "[pdf-bridge] #bs%d stratum: %s (%dx%d keep=%d)\n",
                    page, outU8.c_str(), st.w, st.h, (int)sk.size());
        return outU8;
    });
    return r.empty() ? nullptr : setBuf(r);
}

// (#2960) "#pgN": 增量提取该页图层对象 → 片段 .fcc(画布=主工程画布),
// 并把该页写回基线并入主工程 sidecar(宿主保存时原样嵌入 metadata.json)。
// 幂等: 片段存在且不早于 PDF mtime → 直返(不重复解析; sidecar 已含基线)。
// (#2971) 提取经 pdfengine(Clean 复用常驻 doc) + singleflight 同请求去重 +
// sidecar 读改写串行(多页 #pgN 并发) + 磁盘缓存计数上报。
static const char* servePageFragment(const std::string& realPath, int page) {
    if (realPath.empty() || page < 0) return nullptr;
    std::filesystem::path src = pdfpaths::pdfFsPathFromUtf8(realPath);
    auto projMain = mainProjectPathFor(src);
    if (projMain.empty()) return nullptr;
    const std::string projMainU8 = pdfpaths::pdfFsPathToUtf8(projMain);

    bool okDir = false;
    auto cache = cacheDirFor(src, &okDir);
    if (!okDir) return nullptr;
    auto frag = cache / pdfpaths::pdfFsPathFromUtf8(
            pdfpaths::pdfFsPathToUtf8(src.stem()) + "_pg" + std::to_string(page) + ".fcc");
    const std::string fragU8 = pdfpaths::pdfFsPathToUtf8(frag);

    const std::string r = singleflightRun(fragU8, [&]() -> std::string {
        // 幂等缓存(同 #bg 口径: 产物代际 ≥ 源文件代际即命中; #2995 另须 .fcc 内
        // 提取代际 pdf_extract_rev == 当前值 — 旧算法产物重提取覆盖, 防陈旧框)
        if (std::filesystem::exists(frag) && mtimeOf(frag) >= mtimeOf(src)) {
            if (fccRevCurrent(frag)) {
                pdfengine::statAddDiskCache(true);
                pdfengine::statLog("pg-cache-hit");
                fprintf(stderr, "[pdf-bridge] #pg%d 命中缓存: %s\n", page, fragU8.c_str());
                return fragU8;
            }
            fprintf(stderr, "[pdf-bridge] #pg%d 缓存提取代际旧(rev!=%d), 重提取: %s\n",
                    page, pdftxt::kExtractRev, fragU8.c_str());
        }
        pdfengine::statAddDiskCache(false);
        // 画布基准 = 主工程画布(宿主逐层铺到同一画布, 尺寸不一致会错位);
        // 主工程未建 → 该页自身画布(#pgN 通常在进编辑后请求, 此路径为兜底)
        // canvas 读与 sidecar 写各自短临界区(sidecar 锁), 重提取在锁外并行
        int canvasW = 0, canvasH = 0;
        {
            std::lock_guard<std::mutex> lk(s_sidecarMutex);
            pdffcc::FccProjectIn in;
            if (pdffcc::loadFccProjectCurves(projMainU8, in)) {
                canvasW = in.canvasW;
                canvasH = in.canvasH;
            }
        }

        pdfvec::ExtractOptions opt;
        opt.dpi = kEditDpi;
        pdffcc::FccProject fragProj;
        pdfvec::PageBaselines base;
        pdfvec::ExtractStats st;
        if (!pdfvec::extractPdfPageFragment(realPath, page, canvasW, canvasH,
                                            fragProj, base, opt, &st)) {
            fprintf(stderr, "[pdf-bridge] #pg%d 增量提取失败: %s\n", page, realPath.c_str());
            return {};
        }

        // 片段 metadata(诊断用; 基线串格式与全量提取逐页条目同口径)
        const std::string ps = std::to_string(page);
        fragProj.metadataJson = "{\"fcc_edit_source\":\"" + jsonPath(realPath) +
            "\",\"pdf_page\":" + ps +
            ",\"pdf_dpi\":" + std::to_string((int)(kEditDpi + 0.5)) +
            ",\"pdf_extract_rev\":" + std::to_string(pdftxt::kExtractRev) +
            ",\"pdf_fragment\":1" +
            ",\"pdf_page_sigs\":\"" + ps + ":" + pdffcc::sigToHex(base.pageSig) + "\"" +
            ",\"pdf_obj_sigs\":\"" + ps + ":" + base.objSigs + "\"" +
            ",\"pdf_img_sigs\":\"" + ps + ":" + base.imgSigs + "\"" +
            ",\"pdf_text_sigs\":\"" +
                (base.textSigs.empty() ? "" : ps + ":" + base.textSigs) + "\"}";

        if (!pdffcc::saveFccProject(fragU8, fragProj)) {
            fprintf(stderr, "[pdf-bridge] #pg%d 片段落盘失败: %s\n", page, fragU8.c_str());
            return {};
        }

        // 该页基线并入主工程 sidecar(写回未编辑判定/对象捕获依据; obj/img 恒有
        // 条目, text 无 run → 删除该页条目); sidecar 读改写锁内串行(#pgN 并发)
        {
            std::lock_guard<std::mutex> lk(s_sidecarMutex);
            if (std::filesystem::exists(projMain)) {
                const std::string psig = pdffcc::sigToHex(base.pageSig);
                pdffcc::mergeSidecarPageEntry(projMainU8, "pdf_page_sigs", page, &psig);
                pdffcc::mergeSidecarPageEntry(projMainU8, "pdf_obj_sigs", page, &base.objSigs);
                pdffcc::mergeSidecarPageEntry(projMainU8, "pdf_img_sigs", page, &base.imgSigs);
                pdffcc::mergeSidecarPageEntry(projMainU8, "pdf_text_sigs", page,
                                              base.textSigs.empty() ? nullptr : &base.textSigs);
            } else {
                fprintf(stderr, "[pdf-bridge] #pg%d 主工程未建(基线未并入 sidecar): %s\n",
                        page, projMainU8.c_str());
            }
        }
        pdfengine::statLog("pg-fragment");
        fprintf(stderr, "[pdf-bridge] #pg%d 片段: %s layers=%d canvas=%dx%d "
                        "(fill=%d stroke=%d img=%d text=%d)\n",
                page, fragU8.c_str(), (int)fragProj.layers.size(),
                fragProj.canvasW, fragProj.canvasH, st.curvesFill, st.curvesStroke,
                st.imagesExtracted, (int)(base.textSigs.empty() ? 0 : 1));
        return fragU8;
    });
    return r.empty() ? nullptr : setBuf(r);
}

// (#2960) "#thN[:maxDim]": 单页缩略图 PNG(等比长边<=maxDim, 默认 256)
// (#2971) engine(Clean 复用) + singleflight + 缓存计数
static const char* serveThumbnail(const std::string& realPath, int page, int maxDim) {
    if (realPath.empty() || page < 0) return nullptr;
    if (maxDim <= 0) maxDim = kThumbDefaultMaxDim;
    std::filesystem::path src = pdfpaths::pdfFsPathFromUtf8(realPath);
    bool okDir = false;
    auto cache = cacheDirFor(src, &okDir);
    if (!okDir) return nullptr;
    auto out = cache / pdfpaths::pdfFsPathFromUtf8(
            pdfpaths::pdfFsPathToUtf8(src.stem()) + "_p" + std::to_string(page) +
            "_th" + std::to_string(maxDim) + ".png");
    const std::string outU8 = pdfpaths::pdfFsPathToUtf8(out);
    const std::string r = singleflightRun(outU8, [&]() -> std::string {
        // 幂等缓存: 缩略图不早于 PDF mtime → 直返
        if (std::filesystem::exists(out) && mtimeOf(out) >= mtimeOf(src)) {
            pdfengine::statAddDiskCache(true);
            return outU8;
        }
        pdfengine::statAddDiskCache(false);
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        if (!pdfvec::renderPageThumbnail(realPath, page, maxDim, rgba, w, h)) {
            fprintf(stderr, "[pdf-bridge] #th%d 缩略图渲染失败: %s\n", page, realPath.c_str());
            return {};
        }
        std::string png = pdffcc::encodePngRgba(rgba, w, h);
        if (png.empty() || !writeFileLocal(out, png)) return {};
        pdfengine::statAddPng(png.size());
        fprintf(stderr, "[pdf-bridge] #th%d 缩略图: %s (%dx%d)\n",
                page, outU8.c_str(), w, h);
        return outU8;
    });
    return r.empty() ? nullptr : setBuf(r);
}

const char* makeEditProject(const char* sourcePath) {
    if (!sourcePath || !*sourcePath) return nullptr;
    // (#2971) 大锁废除: 各分支并发安全(engine 渲染/singleflight 去重/sidecar
    // 短锁); s_projectBuf 为 thread_local(宿主多线程并发调用安全)
    s_projectBuf[0] = '\0';

    // 后缀分派: 最后一个 '#' 之后为 token(宿主可叠加 "src#p3#bg1" 形态 →
    // token=bg1, real=src#p3 由处理者再剥页键)。token 非已知形态 → 整串是物理
    // 路径(文件名可含 '#')。
    const std::string pathStr(sourcePath);
    std::string real = pathStr, token;
    auto hashPos = pathStr.rfind('#');
    if (hashPos != std::string::npos) {
        std::string t = pathStr.substr(hashPos + 1);
        if (isSuffixToken(t)) {
            real = pathStr.substr(0, hashPos);
            token = t;
        }
    }

    // ---- #bg<N>[@<M>] / #bgnt<N>[@<M>] / #bgrm<N>:<csv>[@<M>] — 惰性背景
    //      (#2952 语义不变; #2983-R11 可选 @M 目标渲染长边像素档) ----
    if (token.rfind("bg", 0) == 0) {
        // (#2983-R11) 先剥 @M 分辨率档段, 主体解析与旧形态完全一致
        std::string body;
        int targetDim = 0;
        if (!splitResTag(token, body, targetDim)) {
            fprintf(stderr, "[pdf-bridge] #bg 拒绝(@段非法): token=%s\n", token.c_str());
            return nullptr;   // isSuffixToken 已拦, 防御性兜底
        }
        // body 已剥去 '#': "bgN"/"bgntN"/"bgrmN:<csv>" → 数字起始偏移 = 2 (+2 变体)
        bool removeAllText = body.compare(2, 2, "nt") == 0;
        bool rmMode = body.compare(2, 2, "rm") == 0;
        size_t numOff = 2 + ((removeAllText || rmMode) ? 2 : 0);
        int bgPage = atoi(body.c_str() + numOff);
        std::string tagBase = "_bg";
        std::vector<int> rmObjs;
        if (rmMode) {
            size_t colon = body.find(':', numOff);
            if (colon != std::string::npos) {
                size_t q = colon + 1;
                while (q < body.size()) {
                    size_t comma = body.find(',', q);
                    rmObjs.push_back(atoi(body.c_str() + q));
                    if (comma == std::string::npos) break;
                    q = comma + 1;
                }
            }
            // 缓存名含删除集签名: 不同删除集不得复用同一 PNG(陈旧=重影/消失)
            uint64_t h = 14695986419422450485ULL;
            for (int v : rmObjs) { h ^= (uint64_t)(unsigned)v; h *= 1099511628211ULL; }
            char tb[32];
            snprintf(tb, sizeof tb, "_rm%llx", (unsigned long long)h);
            tagBase = tb;
        } else if (removeAllText) {
            tagBase = "_bgnt";
        }
        // (#2983-R11) 缓存名含分辨率维度: 不同分辨率独立缓存, 防低清缓存命中
        // 高分辨率请求返回模糊背景; 无 @段 = 旧缓存名(兼容命中)
        if (targetDim > kMaxRenderDim) targetDim = kMaxRenderDim;
        const std::string tag = tagBase +
            (targetDim > 0 ? "_d" + std::to_string(targetDim) : "") + ".png";
        auto hashPos2 = real.find("#p");       // 混合后缀防御剥离
        if (hashPos2 != std::string::npos) real.resize(hashPos2);
        if (bgPage < 0 || real.empty()) {
            fprintf(stderr, "[pdf-bridge] #bg 拒绝: token=%s real=%s p%d\n",
                    token.c_str(), real.c_str(), bgPage);
            return nullptr;
        }
        std::filesystem::path src = pdfpaths::pdfFsPathFromUtf8(real);
        bool okDir = false;
        auto cache = cacheDirFor(src, &okDir);
        if (!okDir) {
            fprintf(stderr, "[pdf-bridge] #bg 缓存目录不可用: %s\n", real.c_str());
            return nullptr;
        }
        auto out = cache / pdfpaths::pdfFsPathFromUtf8(
                pdfpaths::pdfFsPathToUtf8(src.stem()) + "_p" + std::to_string(bgPage) + tag);
        const std::string outU8 = pdfpaths::pdfFsPathToUtf8(out);
        // (#2971 #15120 免重复渲染) #bg 补磁盘幂等缓存(与 #bs/#th 同口径: 产物
        // ≥ 源 mtime → 直返不重渲; 写回后 mtime 变自动失效) + singleflight 并发
        // 同请求去重 + 渲染计数上报
        const std::string r = singleflightRun(outU8, [&]() -> std::string {
            if (std::filesystem::exists(out) && mtimeOf(out) >= mtimeOf(src)) {
                pdfengine::statAddDiskCache(true);
                pdfengine::statLog("bg-cache-hit");
                return outU8;
            }
            pdfengine::statAddDiskCache(false);
            // (#2983-R11) @M 目标档: 页等比光栅化到长边 M(等效 dpi = M/页pt×72),
            // 矢量重光栅化放大保清晰; 与同 @M 的 #bs 渲染尺寸一致(宿主分层叠加
            // 对齐)。无 @段 = kEditDpi 默认档(现行为)
            double bgDpi = kEditDpi;
            if (targetDim > 0) {
                const double ptLong = pageLongSidePt(real, bgPage);
                if (ptLong <= 0) {
                    fprintf(stderr, "[pdf-bridge] #bg%d 页尺寸不可得, 拒绝@%d: %s\n",
                            bgPage, targetDim, real.c_str());
                    return {};
                }
                bgDpi = (double)targetDim / ptLong * 72.0;
            }
            pdfvec::PageBg bg;
            if (!pdfvec::renderPageBackgroundOnly(real, bgPage, bgDpi, bg, removeAllText,
                                                  rmMode ? &rmObjs : nullptr)) {
                fprintf(stderr, "[pdf-bridge] 惰性背景渲染失败%s: %s p%d\n",
                        (removeAllText || rmMode) ? "(去文字)" : "", real.c_str(), bgPage);
                return {};
            }
            std::string png = pdffcc::encodePngRgba(bg.rgba, bg.w, bg.h);
            if (png.empty()) {
                fprintf(stderr, "[pdf-bridge] #bg PNG编码空: p%d %dx%d rgba=%zu\n",
                        bgPage, bg.w, bg.h, bg.rgba.size());
                return {};
            }
            pdfengine::statAddPng(png.size());
            if (!writeFileLocal(out, png)) {
                fprintf(stderr, "[pdf-bridge] #bg 落盘失败: %s (%zu bytes)\n",
                        outU8.c_str(), png.size());
                return {};
            }
            return outU8;
        });
        return r.empty() ? nullptr : setBuf(r);
    }

    // ---- #pgN — 增量提取单页图层片段(#2960) ----
    if (token.rfind("pg", 0) == 0) {
        auto hashPos2 = real.find("#p");
        if (hashPos2 != std::string::npos) real.resize(hashPos2);
        return servePageFragment(real, atoi(token.c_str() + 2));
    }

    // ---- #bs<N>:<keepCsv>[@<M>] — 分层stratum渲染(#2966; @M=#2983-R11) ----
    if (token.rfind("bs", 0) == 0) {
        auto hashPos2 = real.find("#p");
        if (hashPos2 != std::string::npos) real.resize(hashPos2);
        // (#2983-R11) 剥 @M 段后按旧形态解析页号/keep 集(isSuffixToken 已校验)
        std::string body;
        int targetDim = 0;
        if (!splitResTag(token, body, targetDim)) {
            fprintf(stderr, "[pdf-bridge] #bs 拒绝(@段非法): token=%s\n", token.c_str());
            return nullptr;
        }
        int page = atoi(body.c_str() + 2);
        size_t colon = body.find(':', 2);
        std::vector<int> keep;
        if (colon != std::string::npos) {
            size_t q = colon + 1;
            while (q < body.size()) {   // isSuffixToken 已校验纯数字项
                size_t comma = body.find(',', q);
                size_t end = (comma == std::string::npos) ? body.size() : comma;
                if (end > q) keep.push_back(atoi(body.c_str() + q));
                if (comma == std::string::npos) break;
                q = comma + 1;
            }
        }
        if (colon == std::string::npos) {   // 空集("#bsN:")合法, 无冒号形态拒绝
            fprintf(stderr, "[pdf-bridge] #bs 拒绝(协议 #bsN:keepCsv): token=%s\n",
                    token.c_str());
            return nullptr;
        }
        return serveStratum(real, page, keep, targetDim);
    }

    // ---- #thN[:maxDim] — 单页缩略图(#2960; 本身已带 maxDim, @段无意义被忽略) ----
    if (token.rfind("th", 0) == 0) {
        auto hashPos2 = real.find("#p");
        if (hashPos2 != std::string::npos) real.resize(hashPos2);
        std::string body;
        int resIgnored = 0;
        splitResTag(token, body, resIgnored);   // isSuffixToken 已保证合法
        int page = atoi(body.c_str() + 2);
        size_t colon = body.find(':', 2);
        int maxDim = (colon != std::string::npos) ? atoi(body.c_str() + colon + 1) : 0;
        return serveThumbnail(real, page, maxDim);
    }

    // ---- 无后缀 / "#pN": 懒提取入口页 ----
    // (#3026) .fcc 工程输入拦截: 宿主(修复前的旧版)会把原生 .fcc 工程路径传入,
    // 其 mainProjectPathFor 缓存名 .fcc_cache/<stem>.fcc 与工程 stem 同名撞车,
    // 下方既有缓存命中会把用户打开的原生工程顶替成旧缓存工程(其 metadata 的
    // fcc_edit_source 指向可能已删除的 PDF → 保存写回必失败)。.fcc 输入时:
    // 自身可加载且含 pdf_all_pages 的多页全量派生工程 → 直返自身(工程即完整
    // 数据, 无需缓存); 否则 → nullptr(非插件管理对象, 交还宿主原路径)。
    // .pdf 输入的既有缓存/提取逻辑不受影响。
    {
        std::string realB = real;   // 剥尾部 #pN 页键(防御双页键形态; 常规已由 token 分派剥除)
        {
            auto hp = realB.rfind("#p");
            if (hp != std::string::npos && hp + 2 < realB.size() &&
                realB.find_first_not_of("0123456789", hp + 2) == std::string::npos)
                realB.resize(hp);
        }
        // 扩展名 .fcc 判定(ASCII 大小写不敏感)
        bool isFcc = realB.size() >= 4;
        for (size_t i = 0; isFcc && i < 4; ++i) {
            char c = realB[realB.size() - 4 + i];
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            isFcc = (c == ".fcc"[i]);
        }
        if (isFcc) {
            pdffcc::FccProjectIn in;
            if (pdffcc::loadFccProjectCurves(realB, in) &&
                in.metadataJson.find("\"pdf_all_pages\"") != std::string::npos) {
                std::set<int> pages;
                for (const auto& l : in.layers)
                    if (l.page >= 0) pages.insert(l.page);
                if (pages.size() > 1) {
                    fprintf(stderr, "[pdf-bridge] (#3026) .fcc 多页全量派生工程直返自身: "
                                    "%s pages=%d\n", realB.c_str(), (int)pages.size());
                    return setBuf(realB);
                }
            }
            fprintf(stderr, "[pdf-bridge] (#3026) .fcc 非插件全量派生工程, 交还宿主: %s\n",
                    realB.c_str());
            return nullptr;
        }
    }
    std::filesystem::path src = pdfpaths::pdfFsPathFromUtf8(real);
    if (src.empty()) return nullptr;
    int entryPage = -1;
    if (!token.empty()) entryPage = atoi(token.c_str() + (token[0] == 'p' ? 1 : 0));
    if (entryPage < 0) entryPage = s_curPage;

    auto proj = mainProjectPathFor(src);
    if (proj.empty()) return nullptr;
    const std::string projU8 = pdfpaths::pdfFsPathToUtf8(proj);

    // (#2971) singleflight: 并发 enter 同工程去重(提取+落盘只做一次)
    const std::string r = singleflightRun(projU8, [&]() -> std::string {
    // 兼容(#2960): 既有工程已含多页图层(旧全量工程 / #pgN 增量合并过) →
    // 不重提取(懒初始化会把其他页图层冲掉), 直返既有路径。
    // (#2995) 仅当 .fcc 内提取代际 pdf_extract_rev == 当前值才命中; 旧代际 →
    // 重提取覆盖(其余页由 #pgN 增量重新并入)。
    {
        pdffcc::FccProjectIn in;
        if (pdffcc::loadFccProjectCurves(projU8, in) &&
            in.metadataJson.find("\"pdf_all_pages\"") != std::string::npos) {
            std::set<int> pages;
            for (const auto& l : in.layers)
                if (l.page >= 0) pages.insert(l.page);
            if (pages.size() > 1 && metaRevCurrent(in.metadataJson)) {
                fprintf(stderr, "[pdf-bridge] 既有全量/多页工程, 跳过重提取: %s pages=%d\n",
                        projU8.c_str(), (int)pages.size());
                return projU8;
            }
        }
    }

    pdfvec::ExtractOptions opt;
    opt.dpi = kEditDpi;
    pdffcc::FccProject projData;
    pdfvec::ExtractStats stats;
    if (!pdfvec::extractPdfLazy(real, entryPage, projData, opt, &stats)) {
        fprintf(stderr, "[pdf-bridge] 入口页懒提取失败: %s entry=%d\n",
                real.c_str(), entryPage);
        return {};
    }
    if (!pdffcc::saveFccProject(projU8, projData)) {
        fprintf(stderr, "[pdf-bridge] 工程落盘失败: %s\n", projU8.c_str());
        return {};
    }
    fprintf(stderr, "[pdf-bridge] 编辑工程(懒·仅入口页): %s entry=P%d layers=%d "
                    "(fill=%d stroke=%d img=%d removed=%d)\n",
            projU8.c_str(), entryPage + 1, (int)projData.layers.size(),
            stats.curvesFill, stats.curvesStroke, stats.imagesExtracted,
            stats.pathsRemoved);
    return projU8;
    });
    return r.empty() ? nullptr : setBuf(r);
}

int saveBackToSource(const char* sourcePath, const char* projectPath) {
    if (!sourcePath || !projectPath) return 0;
    // 剥离虚拟页后缀 #pN: 写回按物理 PDF 文件操作(工程 metadata + 图层 page 定页)
    std::string real(sourcePath);
    {
        auto hashPos = real.find("#p");
        if (hashPos != std::string::npos) real.resize(hashPos);
    }
    // 写回模式: 工程 metadata fcc_writeback_mode(默认 objects)
    std::string mode = "objects";
    {
        pdffcc::FccProjectIn in;
        if (pdffcc::loadFccProjectCurves(projectPath, in)) {
            auto pos = in.metadataJson.find("\"fcc_writeback_mode\"");
            if (pos != std::string::npos) {
                auto colon = in.metadataJson.find(':', pos);
                if (colon != std::string::npos) {
                    auto q1 = in.metadataJson.find('\"', colon);
                    auto q2 = q1 == std::string::npos ? std::string::npos
                            : in.metadataJson.find('\"', q1 + 1);
                    if (q1 != std::string::npos && q2 != std::string::npos)
                        mode = in.metadataJson.substr(q1 + 1, q2 - q1 - 1);
                }
            }
        }
    }
    pdfwb::WritebackStats st;
    std::string outPdf;
    bool ok = pdfwb::writebackFccToPdf(projectPath, mode, real.c_str(), &outPdf, &st);
    fprintf(stderr, "[pdf-bridge] 写回 %s(%s): %s (pages=%d created=%d skipped=%d unmodified=%d "
                    "removed=%d objects=%d annots=%d)\n",
            sourcePath, mode.c_str(), ok ? "成功" : "失败",
            st.pagesWritten, st.pagesCreated, st.pagesSkipped, st.pagesUnmodified,
            st.pathsRemoved, st.objectsWritten, st.annotsWritten);
    return ok ? 1 : 0;
}

} // namespace pdfbridge
