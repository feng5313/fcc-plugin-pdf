// pdf_pdfium_engine.h — PDFium 渲染引擎(#2971)
// ============================================================================
// 架构(实测定案): 单 worker 串行任务队列 + 每 worker 私有 FPDF_DOCUMENT 池
//   + 全局共享文档字节池(LRU) + 跨调用线程并行(PNG/像素转换/IO)。
//   ⚠️ PDFium 跨文档并发**不安全**(压力单测实证: 并发 LoadMemDocument 间歇
//   null / 懒解析触碰全局对象池致渲染 hash 与串行不一致 / ACCESS_VIOLATION
//   崩溃 — fpdfview.h:11 官方声明成立) → PDFium 全部调用收敛单线程串行。
//   - 性能路径: ①doc/bytes 池复用免除每请求全档读+全文档重复解析(旧最大
//     开销) ②PNG 编码/BGRA→RGBA/落盘在调用线程(宿主并发池发 N 请求 →
//     插件侧非 PDFium 段真并行) ③singleflight 并发同请求去重(bridge 层)
//   - 字节池 key=(path,mtime,size): 同一文件全档磁盘读只发生一次(池 miss),
//     多请求共享同一份只读 bytes(FPDF_LoadMemDocument 不拷贝缓冲, 契约=
//     bytes 与 doc 同生命周期 → shared_ptr 引用计数保证)
//   - worker 私有 doc 池: Clean 任务复用常驻 doc(免重复解析);
//     Destructive 任务(stratum 删对象/GenerateContent 修改 doc 页字典,
//     重 LoadPage 不恢复)用后即弃 — 下次该 key 重新 LoadMemDocument
//     (bytes 池常驻 → 只付解析 CPU, 不付磁盘 IO)
// 任务同步语义: runWithDoc 阻塞调用线程至完成; 宿主多线程并发调用 →
//   任务入共享队列由 worker 串行执行(调用线程的 PNG/IO 段并行)。fn 内
//   禁止再调 pdfengine API(嵌套 submit 死锁)。
// 渲染统计: 全 atomic 计数组(免重复渲染审计: 静置断言零增量/磁盘缓存命中
//   =只解码不重渲断言), statLog 打 [pdf-stat] stderr 汇总行,
//   renderStatsJson 供宿主 GetProcAddress 查询。
// ============================================================================
#pragma once
#include <cstdint>
#include <functional>
#include <string>

#define NOMINMAX  // fpdfview.h → windows.h min/max 宏污染
#include "fpdfview.h"

namespace pdfengine {

// 引擎生命周期(幂等; 单测进程无 pluginInit 时首次使用自动懒初始化)
void ensureEngine();
void shutdownEngine();
int  workerCount();

// doc 使用模式:
//   Clean       — 任务不改 doc(看图 decode/缩略图/metadata/页数/提取/纯背景):
//                 完成后 doc 留在 worker 池, 同 worker 后续同 key 任务复用
//   Destructive — 任务修改 doc(FPDFPage_RemoveObject/GenerateContent:
//                 stratum keep 删补集/#bgrm 删对象/写回改页): 完成后 doc 即弃
//   Create      — (#15332) 任务用 FPDF_CreateNewDocument() 新建空文档(不读文件
//                 不入池), 用完 FPDF_CloseDocument — 原生工程另存为.pdf 整份重建
enum class DocUse { Clean, Destructive, Create };

// 同步在 worker 线程上以 path 的 FPDF_DOCUMENT 执行 fn, 返回 fn 结果。
// 文件不可读/文档解析失败 → 返回 T{}(值初始化, fn 不执行)。
// 引擎已停机(shutdown 后) → 返回 T{}。
template <class F>
auto runWithDoc(const std::string& path, DocUse use, F&& fn)
    -> decltype(fn((FPDF_DOCUMENT)nullptr));

// (#15332) 同步在 worker 线程上以 FPDF_CreateNewDocument() 新建空文档执行 fn,
// 返回 fn 结果; 用完 FPDF_CloseDocument(不读文件不入池)。
// 引擎已停机 → 返回 T{}(fn 不执行)。fn 内禁止再调 pdfengine API(嵌套死锁)。
template <class F>
auto runWithNewDoc(F&& fn) -> decltype(fn((FPDF_DOCUMENT)nullptr));

// ---------------- 渲染统计(免重复渲染审计 #15120) ----------------
struct StatCounters {
    uint64_t fileReads;        // 全档磁盘读次数(字节池 miss)
    uint64_t fileReadBytes;    // 全档磁盘读总字节
    uint64_t docParses;        // FPDF_LoadMemDocument 次数(全文档解析)
    uint64_t docReuse;         // worker doc 池命中次数(免重复解析)
    uint64_t docDrops;         // Destructive 用后即弃次数
    uint64_t docCreates;       // (#15332) FPDF_CreateNewDocument 新建次数
    uint64_t docAcquireFails;  // doc 不可得(磁盘读/解析失败)
    uint64_t pageLoads;        // FPDF_LoadPage 次数
    uint64_t pageRenders;      // FPDF_RenderPageBitmap 次数(真光栅化)
    uint64_t tasksSubmitted;
    uint64_t tasksExecuted;
    uint64_t pngEncodes;       // PNG 编码次数(bridge 上报)
    uint64_t pngBytes;         // PNG 输出总字节(bridge 上报)
    uint64_t diskCacheHits;    // 磁盘幂等缓存命中(bridge 上报; 命中=只解码不重渲)
    uint64_t diskCacheMisses;  // 磁盘幂等缓存 miss(触发重渲染)
    uint64_t stratumRenders;   // renderPageStratum 入口(含缓存命中, vec 上报)
    uint64_t bgRenders;        // renderPageBackgroundOnly 入口
    uint64_t thumbRenders;     // renderPageThumbnail 入口
};
StatCounters statSnapshot();
void statAddPageLoad();             // FPDF_LoadPage 调用点上报(全部渲染/提取链)
void statAddPageRender();           // FPDF_RenderPageBitmap 调用点上报(真光栅化)
void statAddPng(size_t outBytes);   // bridge: PNG 编码完成
void statAddDiskCache(bool hit);    // bridge: 磁盘幂等缓存命中/miss
void statAddStratum();              // vec: stratum 入口
void statAddBg();
void statAddThumb();
// [pdf-stat] tag=... 汇总 stderr 行(审计观察; CRT printf 线程安全)
void statLog(const char* tag);

// 宿主审计查询导出(extern "C", GetProcAddress 可达):
// 填 JSON 汇总串; 返回写入长度; buf=null/cap<=0 → 返回所需长度(不含\0)
int renderStatsJson(char* buf, int cap);

namespace detail {
// 提交任务并在 worker 上执行; 引擎停机返回 false(调用方自行走失败路径)
// run=doc 可得时执行; fail=doc 不可得时执行(恰一调用)
bool submit(const std::string& path, DocUse use,
            std::function<void(FPDF_DOCUMENT)> run, std::function<void()> fail);
// (#15332) 新建文档任务(worker 侧 FPDF_CreateNewDocument, 不读文件不入池)
bool submitNew(std::function<void(FPDF_DOCUMENT)> run, std::function<void()> fail);
} // namespace detail

} // namespace pdfengine

// ---------------- 模板实现 ----------------
#include <functional>
#include <future>
#include <utility>

namespace pdfengine {

template <class F>
auto runWithDoc(const std::string& path, DocUse use, F&& fn)
    -> decltype(fn((FPDF_DOCUMENT)nullptr)) {
    using T = decltype(fn((FPDF_DOCUMENT)nullptr));
    ensureEngine();
    std::promise<T> pr;
    auto fut = pr.get_future();
    // run/fail 恰一执行: doc 可得 → run(fn 结果入 promise); 不可得 → fail(T{})
    // 闭包按引用捕获 pr/fn — 调用线程阻塞 fut.get() 至完成, 栈存活有保证
    std::function<void(FPDF_DOCUMENT)> run = [&pr, &fn](FPDF_DOCUMENT doc) {
        try { pr.set_value(fn(doc)); }
        catch (...) { pr.set_exception(std::current_exception()); }
    };
    std::function<void()> fail = [&pr]() {
        try { pr.set_value(T{}); } catch (...) {}
    };
    const bool ok = detail::submit(path, use, std::move(run), fail);
    if (!ok) fail();   // 引擎停机: 立即以失败值完成(fut.get() 不挂)
    return fut.get();    // 阻塞至 worker 完成(支持多线程并发调用)
}

// (#15332) 新建文档: 与 runWithDoc 同步语义, doc 来自 FPDF_CreateNewDocument
template <class F>
auto runWithNewDoc(F&& fn) -> decltype(fn((FPDF_DOCUMENT)nullptr)) {
    using T = decltype(fn((FPDF_DOCUMENT)nullptr));
    ensureEngine();
    std::promise<T> pr;
    auto fut = pr.get_future();
    std::function<void(FPDF_DOCUMENT)> run = [&pr, &fn](FPDF_DOCUMENT doc) {
        try { pr.set_value(fn(doc)); }
        catch (...) { pr.set_exception(std::current_exception()); }
    };
    std::function<void()> fail = [&pr]() {
        try { pr.set_value(T{}); } catch (...) {}
    };
    const bool ok = detail::submitNew(std::move(run), fail);
    if (!ok) fail();
    return fut.get();
}

} // namespace pdfengine
