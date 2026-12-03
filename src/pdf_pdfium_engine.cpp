// pdf_pdfium_engine.cpp — PDFium 并行渲染引擎实现(#2971)
// 架构见 pdf_pdfium_engine.h 头注释。锁序: s_queueMutex(任务队列) /
// s_bytesMutex(字节池) / s_statLock(无——计数全 atomic) 各自独立短临界区,
// worker 持 doc 期间不取任何 engine 锁(渲染在 PDFium 内部长时间执行)。
#include "pdf_pdfium_engine.h"
#include "pdf_paths.h"
#include "fpdf_edit.h"   // FPDF_CreateNewDocument(#15332 Create 任务)
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>   // GetSystemTimeAsFileTime 不用; stat 用系统头
#endif
#include <sys/types.h>
#include <sys/stat.h>

namespace pdfengine {

namespace {

// ---- 全局配置 ----
// (#2971 实测定案) PDFium 跨文档并发**不安全**: 压力单测实证并发
// FPDF_LoadMemDocument/懒解析(lazy parse 在 LoadPage/Render 期触碰全局
// 对象池/字体缓存, 非 parse 期锁可覆盖)→ 间歇 LoadMemDocument 返回 null、
// 渲染结果 hash 与串行不一致、ACCESS_VIOLATION 崩溃 — fpdfview.h:11 官方
// "非线程安全"声明成立。故 engine 收敛为**单 worker 串行队列**:
//   - PDFium 全部调用单线程串行(无任何并发竞争);
//   - 跨调用线程的并行收益落在 PNG 编码/BGRA→RGBA 转换/磁盘 IO/落盘
//     (bridge 层, 调用线程各自并行, 不触碰 PDFium);
//   - doc/bytes 池复用免重复解析/重复读盘(串行内纯收益)。
constexpr int    kWorkers = 1;               // 单 worker: PDFium 全串行(见上)
constexpr size_t kBytesPoolMaxBytes = 512u << 20; // 字节池总量上限(512MB)
constexpr size_t kBytesPoolMaxEntries = 16;       // 字节池条目上限
constexpr int    kWorkerDocMaxEntries = 2;        // 每 worker 私有 doc 池上限

// ---- 统计计数(全 atomic; statSnapshot 汇总) ----
struct AtomicStats {
    std::atomic<uint64_t> fileReads{0}, fileReadBytes{0};
    std::atomic<uint64_t> docParses{0}, docReuse{0}, docDrops{0};
    std::atomic<uint64_t> docCreates{0};   // (#15332) FPDF_CreateNewDocument 次数
    std::atomic<uint64_t> docAcquireFails{0};   // doc 不可得(读盘/解析失败)
    std::atomic<uint64_t> readFails{0};         // 磁盘读失败(fopen/ferror/size不符)
    std::atomic<uint64_t> parseFails{0};        // FPDF_LoadMemDocument 返回 null
    std::atomic<uint64_t> pageLoads{0}, pageRenders{0};
    std::atomic<uint64_t> tasksSubmitted{0}, tasksExecuted{0};
    std::atomic<uint64_t> pngEncodes{0}, pngBytes{0};
    std::atomic<uint64_t> diskCacheHits{0}, diskCacheMisses{0};
    std::atomic<uint64_t> stratumRenders{0}, bgRenders{0}, thumbRenders{0};
};
AtomicStats g_stats;

// ---- 文件 stat(路径键: mtime+size; 失败=epoch/0 → 缓存判定偏"过期") ----
struct FileStamp { long long mtime = 0; long long size = 0; };
FileStamp stampOf(const std::string& utf8Path) {
    FileStamp st;
#ifdef _WIN32
    struct _stat64 s;
    if (_wstat64(pdfpaths::pdfWideFromUtf8(utf8Path).c_str(), &s) == 0) {
        st.mtime = (long long)s.st_mtime;
        st.size = (long long)s.st_size;
    }
#else
    struct stat s;
    if (stat(utf8Path.c_str(), &s) == 0) {
        st.mtime = (long long)s.st_mtime;
        st.size = (long long)s.st_size;
    }
#endif
    return st;
}

// ---- 共享文档字节池: key=path → 常驻 bytes(只读共享) ----
// 条目按 (mtime,size) 验效: 不匹配 → 重读替换(写回后 mtime 变, 自动失效)。
// 淘汰=LRU(map 插入序自然淘汰最老? 用 useCount——简化: 超限时删最旧条目,
// shared_ptr 引用计数保证 worker 在用条目不真正释放)。
struct BytesEntry {
    long long mtime = 0, size = 0;
    std::shared_ptr<const std::vector<uint8_t>> bytes;
};
std::mutex s_bytesMutex;
std::map<std::string, std::list<std::pair<std::string, BytesEntry>>::iterator> g_bytesIndex;  // path → list 节点
std::list<std::pair<std::string, BytesEntry>> g_bytesLru;  // front=最新
size_t g_bytesTotal = 0;

// 全档读(UTF-8 路径转宽); 与旧 loadPdfBytes 同语义。
// ⚠️ 严格全量: fread 错误/短读 → false(部分数据入池=静默解析损坏, 实测
// docAcquireFails/hash 不一致根源之一); 读后校验 size 与 stat 一致
static bool readAllBytes(const std::string& utf8Path, std::vector<uint8_t>& out,
                         long long expectSize = -1) {
    FILE* f = nullptr;
#ifdef _WIN32
    f = _wfopen(pdfpaths::pdfWideFromUtf8(utf8Path).c_str(), L"rb");
#else
    f = fopen(utf8Path.c_str(), "rb");
#endif
    if (!f) return false;
    out.clear();
    char buf[65536];
    size_t n;
    bool err = false;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
    if (ferror(f)) err = true;
    fclose(f);
    if (err) return false;
    if (expectSize >= 0 && (long long)out.size() != expectSize) return false;
    return !out.empty();
}

// 取共享 bytes(池 miss → 磁盘全档读一次); 失败返回空 shared_ptr
std::shared_ptr<const std::vector<uint8_t>> acquireBytes(const std::string& path,
                                                         const FileStamp& st) {
    std::unique_lock<std::mutex> lk(s_bytesMutex);
    auto it = g_bytesIndex.find(path);
    if (it != g_bytesIndex.end()) {
        BytesEntry& e = it->second->second;
        if (e.mtime == st.mtime && e.size == st.size) {
            g_bytesLru.splice(g_bytesLru.begin(), g_bytesLru, it->second);  // LRU touch
            return e.bytes;
        }
        // 键失效(写回/外部修改): 摘除旧条目
        g_bytesTotal -= e.bytes->size();
        g_bytesLru.erase(it->second);
        g_bytesIndex.erase(it);
    }
    // miss: 锁外读磁盘(避免大文件读阻塞其他 worker 的 acquire)
    // 二次检查由下方插入竞争容忍(重复读一次无害, 极低概率)
    lk.unlock();
    auto bytes = std::make_shared<std::vector<uint8_t>>();
    if (!readAllBytes(path, *bytes, st.size)) {
        g_stats.readFails.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    g_stats.fileReads.fetch_add(1, std::memory_order_relaxed);
    g_stats.fileReadBytes.fetch_add(bytes->size(), std::memory_order_relaxed);
    lk.lock();
    // 并发竞争: 别的线程可能已插入同键(相同 stamp) → 用别人的
    it = g_bytesIndex.find(path);
    if (it != g_bytesIndex.end() &&
        it->second->second.mtime == st.mtime && it->second->second.size == st.size) {
        return it->second->second.bytes;
    }
    BytesEntry ne;
    ne.mtime = st.mtime;
    ne.size = st.size;
    ne.bytes = bytes;
    g_bytesLru.emplace_front(path, std::move(ne));
    g_bytesIndex[path] = g_bytesLru.begin();
    g_bytesTotal += bytes->size();
    // LRU 淘汰到限额(在用条目被 shared_ptr 引用住, 释放延后到 worker 弃用)
    while (g_bytesLru.size() > kBytesPoolMaxEntries ||
           g_bytesTotal > kBytesPoolMaxBytes) {
        if (g_bytesLru.empty()) break;
        auto& old = g_bytesLru.back();
        g_bytesTotal -= old.second.bytes->size();
        g_bytesIndex.erase(old.first);
        g_bytesLru.pop_back();
    }
    return bytes;
}

// ---- worker(私有 doc 池; 单线程串行执行任务) ----
struct WorkerDoc {
    long long mtime = 0, size = 0;
    FPDF_DOCUMENT doc = nullptr;
    std::shared_ptr<const std::vector<uint8_t>> bytes;  // 与 doc 同生命周期
};
struct Worker {
    std::thread thread;
    std::map<std::string, WorkerDoc> docs;   // 私有 doc 池(path → 常驻实例)
};

// ---- 任务与队列 ----
struct Task {
    std::string path;
    DocUse use = DocUse::Clean;
    std::function<void(FPDF_DOCUMENT)> run;
    std::function<void()> fail;
};
std::mutex s_queueMutex;
std::condition_variable s_queueCV;
std::deque<Task> g_queue;
bool g_stopped = false;

// ---- 引擎全局 ----
std::once_flag g_once;
std::vector<std::unique_ptr<Worker>> g_workers;
bool g_inited = false;

// worker 取/建 path 的 doc(私有池; 键失效/Destructive 弃用后重建)
// 失败返回 nullptr(文件不可读/解析失败——错误已在 acquireBytes 侧计数,
// 与旧路径差异: 不再逐次打 stderr 日志, 由 statLog 汇总观察)
FPDF_DOCUMENT acquireDoc(Worker& w, const std::string& path, DocUse use) {
    const FileStamp st = stampOf(path);
    if (st.size <= 0) return nullptr;   // 文件不存在(与旧 open 失败同语义)
    auto it = w.docs.find(path);
    if (it != w.docs.end()) {
        WorkerDoc& wd = it->second;
        if (wd.mtime == st.mtime && wd.size == st.size) {
            if (use == DocUse::Clean) {
                g_stats.docReuse.fetch_add(1, std::memory_order_relaxed);
                return wd.doc;
            }
            // Destructive 前置: 上一个 destructive 弃用标记后此处无 doc,
            // 但防御同一 doc 被复用于 destructive(理论不达)
        }
        // 键失效: 弃旧实例
        FPDF_CloseDocument(wd.doc);
        w.docs.erase(it);
    }
    auto bytes = acquireBytes(path, st);
    if (!bytes) return nullptr;
    FPDF_DOCUMENT doc = FPDF_LoadMemDocument(bytes->data(), (int)bytes->size(), nullptr);
    if (!doc) {
        g_stats.parseFails.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    g_stats.docParses.fetch_add(1, std::memory_order_relaxed);
    // 私有池超限: 淘汰最旧(map 语义无序 → 简化为先淘汰非当前键的任意一个)
    if ((int)w.docs.size() >= kWorkerDocMaxEntries) {
        auto drop = w.docs.begin();
        if (drop != w.docs.end() && drop->first == path) ++drop;
        if (drop != w.docs.end()) {
            FPDF_CloseDocument(drop->second.doc);
            w.docs.erase(drop);
        }
    }
    WorkerDoc wd;
    wd.mtime = st.mtime;
    wd.size = st.size;
    wd.doc = doc;
    wd.bytes = bytes;
    w.docs.emplace(path, std::move(wd));
    return doc;
}

void dropDoc(Worker& w, const std::string& path) {
    auto it = w.docs.find(path);
    if (it == w.docs.end()) return;
    FPDF_CloseDocument(it->second.doc);
    w.docs.erase(it);
    g_stats.docDrops.fetch_add(1, std::memory_order_relaxed);
}

void workerMain(Worker& w) {
    while (true) {
        Task t;
        {
            std::unique_lock<std::mutex> lk(s_queueMutex);
            s_queueCV.wait(lk, [] { return g_stopped || !g_queue.empty(); });
            if (g_queue.empty()) return;   // stop 且队列排空
            t = std::move(g_queue.front());
            g_queue.pop_front();
        }
        g_stats.tasksExecuted.fetch_add(1, std::memory_order_relaxed);
        // (#15332) Create 任务: 新建空文档(不读文件不入池), 执行后即弃
        if (t.use == DocUse::Create) {
            FPDF_DOCUMENT doc = FPDF_CreateNewDocument();
            if (!doc) {
                g_stats.docAcquireFails.fetch_add(1, std::memory_order_relaxed);
                if (t.fail) t.fail();
                continue;
            }
            g_stats.docCreates.fetch_add(1, std::memory_order_relaxed);
            t.run(doc);
            FPDF_CloseDocument(doc);
            continue;
        }
        FPDF_DOCUMENT doc = acquireDoc(w, t.path, t.use);
        if (!doc) {
            g_stats.docAcquireFails.fetch_add(1, std::memory_order_relaxed);
            if (t.fail) t.fail();
            continue;
        }
        t.run(doc);
        if (t.use == DocUse::Destructive) dropDoc(w, t.path);
    }
}

void engineInitImpl() {
    FPDF_InitLibrary();
    // 进程退出自动停机(join 全部 worker): 测试进程无 pluginShutdown 时,
    // worker 线程对象析构(joinable)会 std::terminate(stdout 缓冲丢失+abort)。
    // atexit LIFO 保证早于本 TU 全局(mutex/CV)析构; shutdownEngine 幂等
    // (插件链 pluginShutdown 先跑, 此处全部空操作)。
    std::atexit(&shutdownEngine);
    for (int i = 0; i < kWorkers; i++) {
        auto w = std::make_unique<Worker>();
        w->thread = std::thread(workerMain, std::ref(*w));
        g_workers.push_back(std::move(w));
    }
    g_inited = true;
}

} // namespace

void ensureEngine() {
    std::call_once(g_once, engineInitImpl);
    // shutdown 后 call_once 不再触发 → g_inited=false 时直接空转
}

void shutdownEngine() {
    {
        std::lock_guard<std::mutex> lk(s_queueMutex);
        if (g_stopped && g_workers.empty()) return;   // 幂等: 已停机
        g_stopped = true;
    }
    s_queueCV.notify_all();
    for (auto& w : g_workers)
        if (w->thread.joinable()) w->thread.join();
    // join 后无并发: 清 doc 池(各 worker doc 引用 bytes shared_ptr)
    for (auto& w : g_workers) {
        for (auto& kv : w->docs) FPDF_CloseDocument(kv.second.doc);
        w->docs.clear();
    }
    g_workers.clear();
    {
        std::lock_guard<std::mutex> lk(s_bytesMutex);
        g_bytesIndex.clear();
        g_bytesLru.clear();
        g_bytesTotal = 0;
    }
    if (g_inited) {
        FPDF_DestroyLibrary();
        g_inited = false;
    }
}

int workerCount() {
    return (int)g_workers.size();
}

namespace detail {
bool submit(const std::string& path, DocUse use,
            std::function<void(FPDF_DOCUMENT)> run, std::function<void()> fail) {
    if (!g_inited) return false;   // 未初始化/已停机
    {
        std::lock_guard<std::mutex> lk(s_queueMutex);
        if (g_stopped) return false;
        Task t;
        t.path = path;
        t.use = use;
        t.run = std::move(run);
        t.fail = std::move(fail);
        g_queue.push_back(std::move(t));
        g_stats.tasksSubmitted.fetch_add(1, std::memory_order_relaxed);
    }
    s_queueCV.notify_one();
    return true;
}

// (#15332) 新建文档任务: path 空 + use=Create(worker 侧 CreateNewDocument)
bool submitNew(std::function<void(FPDF_DOCUMENT)> run, std::function<void()> fail) {
    if (!g_inited) return false;
    {
        std::lock_guard<std::mutex> lk(s_queueMutex);
        if (g_stopped) return false;
        Task t;
        t.path.clear();
        t.use = DocUse::Create;
        t.run = std::move(run);
        t.fail = std::move(fail);
        g_queue.push_back(std::move(t));
        g_stats.tasksSubmitted.fetch_add(1, std::memory_order_relaxed);
    }
    s_queueCV.notify_one();
    return true;
}
} // namespace detail

StatCounters statSnapshot() {
    StatCounters c;
    c.fileReads = g_stats.fileReads.load(std::memory_order_relaxed);
    c.fileReadBytes = g_stats.fileReadBytes.load(std::memory_order_relaxed);
    c.docParses = g_stats.docParses.load(std::memory_order_relaxed);
    c.docReuse = g_stats.docReuse.load(std::memory_order_relaxed);
    c.docDrops = g_stats.docDrops.load(std::memory_order_relaxed);
    c.docCreates = g_stats.docCreates.load(std::memory_order_relaxed);
    c.docAcquireFails = g_stats.docAcquireFails.load(std::memory_order_relaxed);
    c.pageLoads = g_stats.pageLoads.load(std::memory_order_relaxed);
    c.pageRenders = g_stats.pageRenders.load(std::memory_order_relaxed);
    c.tasksSubmitted = g_stats.tasksSubmitted.load(std::memory_order_relaxed);
    c.tasksExecuted = g_stats.tasksExecuted.load(std::memory_order_relaxed);
    c.pngEncodes = g_stats.pngEncodes.load(std::memory_order_relaxed);
    c.pngBytes = g_stats.pngBytes.load(std::memory_order_relaxed);
    c.diskCacheHits = g_stats.diskCacheHits.load(std::memory_order_relaxed);
    c.diskCacheMisses = g_stats.diskCacheMisses.load(std::memory_order_relaxed);
    c.stratumRenders = g_stats.stratumRenders.load(std::memory_order_relaxed);
    c.bgRenders = g_stats.bgRenders.load(std::memory_order_relaxed);
    c.thumbRenders = g_stats.thumbRenders.load(std::memory_order_relaxed);
    return c;
}

void statAddPageLoad()  { g_stats.pageLoads.fetch_add(1, std::memory_order_relaxed); }
void statAddPageRender(){ g_stats.pageRenders.fetch_add(1, std::memory_order_relaxed); }
void statAddPng(size_t outBytes) {
    g_stats.pngEncodes.fetch_add(1, std::memory_order_relaxed);
    g_stats.pngBytes.fetch_add(outBytes, std::memory_order_relaxed);
}
void statAddDiskCache(bool hit) {
    if (hit) g_stats.diskCacheHits.fetch_add(1, std::memory_order_relaxed);
    else     g_stats.diskCacheMisses.fetch_add(1, std::memory_order_relaxed);
}
void statAddStratum() { g_stats.stratumRenders.fetch_add(1, std::memory_order_relaxed); }
void statAddBg()      { g_stats.bgRenders.fetch_add(1, std::memory_order_relaxed); }
void statAddThumb()   { g_stats.thumbRenders.fetch_add(1, std::memory_order_relaxed); }

void statLog(const char* tag) {
    StatCounters c = statSnapshot();
    fprintf(stderr,
            "[pdf-stat] %s: fileReads=%llu docParses=%llu docReuse=%llu docDrops=%llu "
            "docCreates=%llu docAcquireFails=%llu pageLoads=%llu pageRenders=%llu "
            "png=%llu(%lluB) diskHit=%llu diskMiss=%llu stratum=%llu bg=%llu "
            "th=%llu tasks=%llu/%llu\n",
            tag,
            (unsigned long long)c.fileReads, (unsigned long long)c.docParses,
            (unsigned long long)c.docReuse, (unsigned long long)c.docDrops,
            (unsigned long long)c.docCreates,
            (unsigned long long)c.docAcquireFails,
            (unsigned long long)c.pageLoads, (unsigned long long)c.pageRenders,
            (unsigned long long)c.pngEncodes, (unsigned long long)c.pngBytes,
            (unsigned long long)c.diskCacheHits, (unsigned long long)c.diskCacheMisses,
            (unsigned long long)c.stratumRenders, (unsigned long long)c.bgRenders,
            (unsigned long long)c.thumbRenders,
            (unsigned long long)c.tasksSubmitted, (unsigned long long)c.tasksExecuted);
}

int renderStatsJson(char* buf, int cap) {
    StatCounters c = statSnapshot();
    char tmp[640];
    int need = snprintf(tmp, sizeof tmp,
        "{\"fileReads\":%llu,\"fileReadBytes\":%llu,\"docParses\":%llu,"
        "\"docReuse\":%llu,\"docDrops\":%llu,\"docCreates\":%llu,"
        "\"docAcquireFails\":%llu,"
        "\"pageLoads\":%llu,\"pageRenders\":%llu,"
        "\"pngEncodes\":%llu,\"pngBytes\":%llu,\"diskCacheHits\":%llu,"
        "\"diskCacheMisses\":%llu,\"stratumRenders\":%llu,\"bgRenders\":%llu,"
        "\"thumbRenders\":%llu,\"tasksSubmitted\":%llu,\"tasksExecuted\":%llu}",
        (unsigned long long)c.fileReads, (unsigned long long)c.fileReadBytes,
        (unsigned long long)c.docParses, (unsigned long long)c.docReuse,
        (unsigned long long)c.docDrops, (unsigned long long)c.docCreates,
        (unsigned long long)c.docAcquireFails,
        (unsigned long long)c.pageLoads,
        (unsigned long long)c.pageRenders, (unsigned long long)c.pngEncodes,
        (unsigned long long)c.pngBytes, (unsigned long long)c.diskCacheHits,
        (unsigned long long)c.diskCacheMisses, (unsigned long long)c.stratumRenders,
        (unsigned long long)c.bgRenders, (unsigned long long)c.thumbRenders,
        (unsigned long long)c.tasksSubmitted, (unsigned long long)c.tasksExecuted);
    if (!buf || cap <= 0) return need + 1;
    if (need >= cap) need = cap - 1;
    memcpy(buf, tmp, (size_t)need);
    buf[need] = '\0';
    return need;
}

} // namespace pdfengine

// 宿主审计查询导出(GetProcAddress(fcc_pdf_plugin.dll, "pdf_plugin_render_stats_json"))
extern "C" __declspec(dllexport)
int pdf_plugin_render_stats_json(char* buf, int cap) {
    return pdfengine::renderStatsJson(buf, cap);
}
