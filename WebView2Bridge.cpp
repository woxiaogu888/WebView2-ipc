/*
 * WebView2Bridge.cpp - 自研桥接核心实现
 * 编译：VS2022 + NuGet Microsoft.Web.WebView2 + Windows SDK
 *
 * 线程模型：
 *   WebMessageReceived 在 UI 线程触发 -> 任务入队 -> 投递到隐藏消息窗口
 *   隐藏窗口的 WndProc 在 UI 线程调用易语言 5 参数入口子程序
 *   SW_Callback 可在任意线程调用 -> 入队 -> 投递到隐藏窗口 -> UI 线程 PostWebMessageAsJson
 */
#ifndef WEBVIEW2BRIDGE_EXPORTS
#define WEBVIEW2BRIDGE_EXPORTS
#endif
#include "WebView2Bridge.h"

/* WebView2.h 用到 interface 宏（typedef interface ICoreWebView2 ...）。
   新版 Windows SDK / VS2026 在纯 C++ 模式下可能不再定义它，
   这里显式补齐，避免 SDK 头第54行报 C4430/C2146。 */
#ifndef interface
#define interface struct
#endif

#include <WebView2.h>
#include <shlwapi.h>
#include <string>
#include <deque>
#include <vector>
#include <map>
#include <mutex>
#include <atomic>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cstdio>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shlwapi.lib")

#define WM_APP_API_DISPATCH    (WM_APP + 1)
#define WM_APP_FLUSH_CALLBACK  (WM_APP + 2)
#define WM_APP_APPLY_CONFIG    (WM_APP + 3)
#define WM_APP_RUN_UI          (WM_APP + 4)

/* 版本号：主*10000 + 次*100 + 修，易语言侧可用 SW_GetVersion() 确认加载的是哪一版
   4.0.0 = 400（分片传输 / 前端超时 / 线程安全导出 / Shutdown 等待）
   4.0.1 = 401（日志脱敏 + SW_SetDevMode 发布加固）
   4.0.2 = 402（.wvpk 资源包：内存加载，源码不落地）
   4.0.3 = 403（.wvpk v2 加密包：RC4 解密后按 v1 解析，兼容旧明文包） */
#define BRIDGE_VERSION 403

/* 单条 WebMessage 的分片阈值（字节）。小于该值原样发送，超过则自动切片。
   JadeView 的 Control/Bulk 双通道思路：控制消息走小包，大载荷分片。
   0 表示关闭分片（退化为整包发送）。 */
static std::mutex g_chunkCfgMutex;
static int g_chunkSize = 128 * 1024;

static HWND g_hostWnd = nullptr;
static HWND g_msgWnd = nullptr;
static std::wstring g_startUrl;
static ICoreWebView2Environment* g_env = nullptr;
static ICoreWebView2Controller* g_controller = nullptr;
static ICoreWebView2* g_webview = nullptr;
static EventRegistrationToken g_msgToken;
static ApiDispatcher g_dispatcher = nullptr;
static std::wstring g_diagDir;          /* 诊断日志目录（SW_Init 里设置） */

/* API 分发诊断日志：把前端报文解析出的字段落到 sw_api_log.txt，
   出问题时可据此判断是解析错、还是易语言侧接收错。内容为 UTF-8。

   级别（SW_SetOption("apiLog", n)）：
     0 = 关闭，一个字节都不写
     1 = 精简（默认）：只记 接口名 / 回调名 / callId / 参数大小 —— 不含参数内容
     2 = 详细：额外记参数前 200 字节（排查用，若含密码会明文落盘，慎用） */
static std::atomic<int> g_apiLogLevel{ 1 };

static void ApiLog(const std::string& line) {
    if (g_apiLogLevel.load() <= 0) return;
    if (g_diagDir.empty()) return;
    std::wstring p = g_diagDir + L"\\sw_api_log.txt";
    FILE* f = _wfopen(p.c_str(), L"ab");
    if (f) { fwrite(line.data(), 1, line.size(), f); fputc('\n', f); fclose(f); }
}
static std::atomic<int> g_sessionId{ 1 };
static std::atomic<bool> g_ready{ false };

/* 开发/发布模式：-1 = 未设置（保持默认，向后兼容）
                    0 = 发布态（调试端口失效、开发者工具与快捷键禁用、日志精简）
                    1 = 开发态（全部放开，由调用方按需开启） */
static std::atomic<int> g_devMode{ -1 };

/* ---------------- 启动配置 ----------------
   默认：允许右键、允许开发者工具、允许缩放、显示状态栏、允许脚本弹窗
   -1 表示"不改动 WebView2 默认值"，0/1 表示显式关闭/开启 */
struct BridgeConfig {
    int contextMenu = -1;
    int devTools = -1;
    int acceleratorKeys = -1;
    int zoom = -1;
    int statusBar = -1;
    int scriptDialogs = -1;
    std::wstring userAgent;
};
static BridgeConfig g_config;
static std::mutex g_configMutex;
static void ApplyConfigToWebView();   /* 前置声明：MsgWndProc 会用到 */

/* ---------- 环境级配置：累积的 Chromium 启动参数 ----------
   这些参数在 SW_Init 里通过 WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS
   传给 WebView2 Loader，创建环境前设置才有效。 */
static std::wstring g_browserArgs;
static std::mutex g_browserArgsMutex;
static void AppendBrowserArg(const std::wstring& arg) {
    if (arg.empty()) return;
    std::lock_guard<std::mutex> lock(g_browserArgsMutex);
    if (!g_browserArgs.empty()) g_browserArgs += L" ";
    g_browserArgs += arg;
}

/* 发布态下剔除调试相关参数：即便误调了 SW_SetDebugPort，
   也不会真的在客户机上开出一个可被任意程序连接的调试端口。 */
static std::wstring StripDebugArgs(const std::wstring& in) {
    std::wstring out;
    size_t i = 0;
    while (i < in.size()) {
        while (i < in.size() && in[i] == L' ') ++i;
        size_t j = i;
        while (j < in.size() && in[j] != L' ') ++j;
        if (j > i) {
            std::wstring tok = in.substr(i, j - i);
            const bool isDebug =
                tok.rfind(L"--remote-debugging-port=", 0) == 0 ||
                tok.rfind(L"--remote-allow-origins=", 0) == 0 ||
                tok.rfind(L"--remote-debugging-pipe", 0) == 0;
            if (!isDebug) {
                if (!out.empty()) out += L' ';
                out += tok;
            }
        }
        i = j;
    }
    return out;
}

struct ApiTask {
    int sessionId, contextId;
    std::string apiName, paramsJson, callbackName;
};
struct CbTask {
    int sessionId, contextId;
    std::string callbackName, resultJson;
};
static std::mutex g_apiMutex;
static std::deque<ApiTask> g_apiQueue;
static std::mutex g_cbMutex;
static std::deque<CbTask> g_cbQueue;

/* ---------- 上行分片接收缓冲 ----------
   前端 params 超过阈值时切成多片，DLL 按 txId 累积，凑齐后
   还原成一次普通的 ApiTask 派发给易语言 —— 易语言侧完全无感知。 */
struct ChunkRx {
    int contextId = 0;
    std::string api, callback, data;
    unsigned long long stamp = 0;
};
static std::mutex g_chunkMutex;
static std::map<std::string, ChunkRx> g_chunkRx;
#define CHUNK_TX_TIMEOUT_MS  60000ULL      /* 单事务最长存活 60 秒 */
#define CHUNK_TX_MAX_BYTES   (64ULL * 1024 * 1024)   /* 单事务上限 64MB */

/* ---------- UI 线程任务队列：让导航/脚本/resize 可从任意线程调用 ----------
   调用方只做「入队 + PostMessage」，真正的 COM 调用统一在 UI 线程完成，
   彻底避免 RPC_E_WRONG_THREAD / 跨线程崩溃。 */
enum UiCmdKind { UI_EXEC_SCRIPT, UI_NAVIGATE, UI_RESIZE };
struct UiCmd {
    UiCmdKind kind = UI_EXEC_SCRIPT;
    std::wstring text;
    RECT rc = { 0, 0, 0, 0 };
};
static std::mutex g_uiMutex;
static std::deque<UiCmd> g_uiQueue;
static DWORD g_uiThreadId = 0;

/* ---------------- 编码转换 ---------------- */
static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static std::string GbkToUtf8(const std::string& s) {
    if (s.empty()) return "";
    int n = MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), &w[0], n);
    return WideToUtf8(w);
}
static std::string Utf8ToGbk(const std::string& s) {
    std::wstring w = Utf8ToWide(s);
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_ACP, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string out(n, '\0');
    WideCharToMultiByte(CP_ACP, 0, w.data(), (int)w.size(), &out[0], n, nullptr, nullptr);
    return out;
}

/* ============================================================
 * 资源包（.wvpk）—— 把整个 web 目录打成一个文件，加载时从内存返回
 *
 * 原理：页面通过虚拟主机 https://app.local/ 加载，DLL 拦截该主机下
 *       所有请求，从内存里的包中取出对应文件直接返回。
 *       好处：
 *         1) html/js/css 不落地，用户看不到也改不了源码
 *         2) 部署只需一个文件，不用同步整个目录
 *         3) 走 https 虚拟主机而非 file://，clipboard / fetch 全部原生可用
 *
 * 容器格式（小端，无压缩）：
 *   [0..3]   "WVPK"
 *   [4..7]   version = 1
 *   [8..11]  fileCount
 *   随后 fileCount 个条目：
 *     nameLen(u16) name(UTF-8 相对路径) offset(u32) size(u32)
 *   offset 为相对【文件开头】的绝对偏移，数据区紧随索引之后。
 * ============================================================ */
#define PACK_MAGIC       "WVPK"
#define PACK_VER         1u   /* v1: 明文包 */
#define PACK_VER_ENC     2u   /* v2: RC4 加密包 */
#define PACK_ENC_CHECK   0x1A2B3C4Du
#define PACK_DEFAULT_KEY "WVPK-WebView2Bridge-2026"
#define PACK_ORIGIN L"https://app.local/"
#define PACK_FILTER L"https://app.local/*"

struct PackEntry {
    unsigned int offset = 0;
    unsigned int size = 0;
    std::string mime;
};
static std::vector<unsigned char> g_packData;
static std::map<std::string, PackEntry> g_packIndex;
static std::mutex g_packMutex;
static std::atomic<bool> g_packReady{ false };
static EventRegistrationToken g_resToken;
static std::string g_packKey = PACK_DEFAULT_KEY;

static std::string PackMime(const std::string& name) {
    struct { const char* ext; const char* mime; } T[] = {
        { ".html", "text/html; charset=utf-8" },
        { ".htm",  "text/html; charset=utf-8" },
        { ".js",   "text/javascript; charset=utf-8" },
        { ".mjs",  "text/javascript; charset=utf-8" },
        { ".css",  "text/css; charset=utf-8" },
        { ".json", "application/json; charset=utf-8" },
        { ".svg",  "image/svg+xml" },
        { ".png",  "image/png" },
        { ".jpg",  "image/jpeg" },
        { ".jpeg", "image/jpeg" },
        { ".gif",  "image/gif" },
        { ".webp", "image/webp" },
        { ".ico",  "image/x-icon" },
        { ".woff", "font/woff" },
        { ".woff2","font/woff2" },
        { ".ttf",  "font/ttf" },
        { ".otf",  "font/otf" },
        { ".wasm", "application/wasm" },
        { ".txt",  "text/plain; charset=utf-8" },
        { ".md",   "text/plain; charset=utf-8" },
        { ".mp3",  "audio/mpeg" },
        { ".mp4",  "video/mp4" },
    };
    for (const auto& t : T) {
        size_t n = strlen(t.ext);
        if (name.size() >= n && _stricmp(name.c_str() + name.size() - n, t.ext) == 0) return t.mime;
    }
    return "application/octet-stream";
}

static unsigned int  RdU32(const unsigned char* p) {
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) | ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}
static unsigned short RdU16(const unsigned char* p) {
    return (unsigned short)((unsigned int)p[0] | ((unsigned int)p[1] << 8));
}

/* ---- RC4 流加密（零依赖，加解密是同一操作；Python 端 wbpack 用同款实现） ----
   v2 包用它把「v1 包体」整体打乱，记事本打开只会看到乱码。
   注意：这是防直读混淆，默认密钥内置在 DLL，不能对抗专业逆向；
   需要更强保护时用 SW_SetPackKey 换成由易语言侧保管的自定义密钥。 */
struct Rc4State { unsigned char S[256]; int i, j; };
static void Rc4Init(Rc4State* st, const unsigned char* key, size_t keyLen) {
    for (int k = 0; k < 256; ++k) st->S[k] = (unsigned char)k;
    int j = 0;
    for (int i = 0; i < 256; ++i) {
        j = (j + st->S[i] + key[i % keyLen]) & 0xFF;
        unsigned char t = st->S[i]; st->S[i] = st->S[j]; st->S[j] = t;
    }
    st->i = 0; st->j = 0;
}
static void Rc4Crypt(Rc4State* st, unsigned char* buf, size_t len) {
    for (size_t n = 0; n < len; ++n) {
        st->i = (st->i + 1) & 0xFF;
        st->j = (st->j + st->S[st->i]) & 0xFF;
        unsigned char t = st->S[st->i]; st->S[st->i] = st->S[st->j]; st->S[st->j] = t;
        buf[n] ^= st->S[(st->S[st->i] + st->S[st->j]) & 0xFF];
    }
}

/* v1 明文包解析（原逻辑，offset 相对文件开头） */
static bool ParsePackV1(const unsigned char* data, size_t size) {
    if (!data || size < 12 || memcmp(data, PACK_MAGIC, 4) != 0) return false;
    if (RdU32(data + 4) != PACK_VER) return false;
    const unsigned int count = RdU32(data + 8);
    if (count == 0 || count > 100000) return false;

    std::map<std::string, PackEntry> idx;
    size_t p = 12;
    for (unsigned int i = 0; i < count; ++i) {
        if (p + 2 > size) return false;
        const unsigned int nameLen = RdU16(data + p); p += 2;
        if (nameLen == 0 || p + nameLen + 8 > size) return false;
        std::string name((const char*)data + p, nameLen); p += nameLen;
        PackEntry e;
        e.offset = RdU32(data + p); p += 4;
        e.size = RdU32(data + p); p += 4;
        if ((size_t)e.offset + e.size > size) return false;
        e.mime = PackMime(name);
        idx[name] = e;
    }
    if (idx.empty()) return false;

    std::lock_guard<std::mutex> lock(g_packMutex);
    g_packData.assign(data, data + size);
    g_packIndex.swap(idx);
    g_packReady = true;
    return true;
}

/* 统一入口：v1 直接解析；v2 先 RC4 解密还原成一份完整 v1 包再解析。
   v2 布局: "WVPK" | ver=2 | plainLen(u32) | check(u32) | cipher
   cipher = RC4(v1包[8:])，即 count + 索引 + 数据区，长度 = plainLen - 8 */
static bool ParsePack(const unsigned char* data, size_t size) {
    if (!data || size < 12 || memcmp(data, PACK_MAGIC, 4) != 0) return false;
    const unsigned int ver = RdU32(data + 4);
    if (ver == PACK_VER) return ParsePackV1(data, size);
    if (ver != PACK_VER_ENC || size < 16) return false;

    const unsigned int plainLen = RdU32(data + 8);
    const unsigned int check = RdU32(data + 12);
    if (check != PACK_ENC_CHECK) return false;
    if (plainLen < 12 || plainLen > (64u << 20)) return false;
    const size_t bodyLen = (size_t)plainLen - 8;
    if (bodyLen != size - 16) return false;          /* 密文长度必须精确匹配 */

    /* 取密钥快照，避免与 SW_SetPackKey 并发读写 */
    std::string key;
    {
        std::lock_guard<std::mutex> lk(g_packMutex);
        key = g_packKey;
    }
    if (key.empty()) key = PACK_DEFAULT_KEY;

    std::vector<unsigned char> plain(plainLen);
    memcpy(plain.data(), PACK_MAGIC, 4);
    plain[4] = 1; plain[5] = 0; plain[6] = 0; plain[7] = 0;   /* version = 1 (LE) */
    memcpy(plain.data() + 8, data + 16, bodyLen);
    Rc4State st;
    Rc4Init(&st, (const unsigned char*)key.data(), key.size());
    Rc4Crypt(&st, plain.data() + 8, bodyLen);

    return ParsePackV1(plain.data(), plain.size());
}

static bool ReadFileAll(const std::wstring& path, std::vector<unsigned char>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {};
    BOOL okSize = GetFileSizeEx(h, &sz);
    if (!okSize || sz.QuadPart <= 0 || sz.QuadPart > (64LL << 20)) { CloseHandle(h); return false; }
    out.resize((size_t)sz.QuadPart);
    DWORD read = 0;
    BOOL ok = ReadFile(h, out.data(), (DWORD)out.size(), &read, nullptr);
    CloseHandle(h);
    return ok && read == out.size();
}

static std::string UrlDecode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int hi = hex(s[i + 1]), lo = hex(s[i + 2]);
            if (hi >= 0 && lo >= 0) { out += (char)((hi << 4) | lo); i += 2; continue; }
        }
        out += s[i];
    }
    return out;
}

/* https://app.local/js/bridge.js?v=1  ->  js/bridge.js */
static std::string UriToRelPath(const std::wstring& uri) {
    std::string u = WideToUtf8(uri);
    const size_t scheme = u.find("://");
    if (scheme != std::string::npos) {
        const size_t slash = u.find('/', scheme + 3);
        u = (slash == std::string::npos) ? "/" : u.substr(slash);
    }
    const size_t tail = u.find_first_of("?#");
    if (tail != std::string::npos) u = u.substr(0, tail);
    while (!u.empty() && u[0] == '/') u.erase(u.begin());
    return UrlDecode(u);
}

/* 从包里取资源并写回响应；找不到返回 404，让页面自己暴露问题 */
static void ServePackResource(ICoreWebView2WebResourceRequestedEventArgs* args, const std::wstring& uri) {
    if (!g_env || !args) return;

    std::lock_guard<std::mutex> lock(g_packMutex);
    std::string rel = UriToRelPath(uri);
    if (rel.empty()) rel = "index.html";

    auto it = g_packIndex.find(rel);
    if (it == g_packIndex.end()) it = g_packIndex.find(rel + "/index.html");

    ICoreWebView2WebResourceResponse* resp = nullptr;
    if (it == g_packIndex.end()) {
        g_env->CreateWebResourceResponse(nullptr, 404, L"Not Found", nullptr, &resp);
        if (resp) { args->put_Response(resp); resp->Release(); }
        return;
    }

    const PackEntry& e = it->second;
    IStream* stream = SHCreateMemStream(g_packData.data() + e.offset, e.size);
    if (!stream) return;
    if (FAILED(g_env->CreateWebResourceResponse(stream, 200, L"OK", nullptr, &resp)) || !resp) {
        stream->Release();
        return;
    }
    stream->Release();
    ICoreWebView2HttpResponseHeaders* h = nullptr;
    if (SUCCEEDED(resp->get_Headers(&h)) && h) {
        std::wstring mime = Utf8ToWide(e.mime);
        h->AppendHeader(L"Content-Type", mime.c_str());
        h->AppendHeader(L"Cache-Control", L"no-cache");
        h->Release();
    }
    args->put_Response(resp);
    resp->Release();
}

/* ---------------- 极简 JSON 字段读取（够桥接协议用，零依赖） ---------------- */
static void SkipWs(const std::string& s, size_t& p) {
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) ++p;
}
/* 把 Unicode 码点按 UTF-8 追加到字符串（用于解码 JSON 的 \uXXXX 转义） */
static void AppendUtf8(std::string& out, unsigned int cp) {
    if (cp < 0x80) {
        out += (char)cp;
    } else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}
/* 读 4 位十六进制；成功返回 true 并前移 p */
static bool ReadHex4(const std::string& s, size_t& p, unsigned int& val) {
    if (p + 4 > s.size()) return false;
    unsigned int v = 0;
    for (int i = 0; i < 4; ++i) {
        char h = s[p + i];
        v <<= 4;
        if (h >= '0' && h <= '9') v |= (unsigned int)(h - '0');
        else if (h >= 'a' && h <= 'f') v |= (unsigned int)(h - 'a' + 10);
        else if (h >= 'A' && h <= 'F') v |= (unsigned int)(h - 'A' + 10);
        else return false;
    }
    p += 4;
    val = v;
    return true;
}
static std::string JsonReadString(const std::string& s, size_t& p) {
    std::string out;
    if (p >= s.size() || s[p] != '"') return out;
    ++p;
    while (p < s.size()) {
        char c = s[p++];
        if (c == '"') break;
        if (c == '\\' && p < s.size()) {
            char e = s[p++];
            if (e == 'n') out += '\n';
            else if (e == 'r') out += '\r';
            else if (e == 't') out += '\t';
            else if (e == 'b') out += '\b';
            else if (e == 'f') out += '\f';
            else if (e == 'u') {
                unsigned int cp = 0;
                if (!ReadHex4(s, p, cp)) { out += '?'; continue; }
                /* 代理对：\uD8xx\uDCxx -> 一个完整码点 */
                if (cp >= 0xD800 && cp <= 0xDBFF && p + 1 < s.size() && s[p] == '\\' && s[p + 1] == 'u') {
                    size_t save = p;
                    p += 2;
                    unsigned int lo = 0;
                    if (ReadHex4(s, p, lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else {
                        p = save;   /* 不是合法低位，回退 */
                    }
                }
                AppendUtf8(out, cp);
            } else out += e;
        } else out += c;
    }
    return out;
}
/* 查找对象键并返回其值的起始位置。
   关键：必须确认命中的是“键”而不是字符串值。
   例如 {"type":"api","api":"ping"} 里首个 "api" 是 type 的值，
   若不加校验就会把 apiName 解析成空串。 */
static size_t FindKey(const std::string& json, const char* key) {
    const std::string needle = std::string("\"") + key + "\"";
    size_t from = 0;
    while (true) {
        size_t p = json.find(needle, from);
        if (p == std::string::npos) return std::string::npos;
        from = p + 1;

        /* 1) 向左跳过空白，前缀必须是 '{' 或 ','，否则是值不是键 */
        bool isKeyPos = false;
        size_t q = p;
        while (q > 0) {
            char prev = json[q - 1];
            if (prev == ' ' || prev == '\t' || prev == '\r' || prev == '\n') { --q; continue; }
            isKeyPos = (prev == '{' || prev == ',');
            break;
        }
        if (!isKeyPos) continue;

        /* 2) 向右跳过空白，必须紧跟 ':' */
        size_t r = p + needle.size();
        SkipWs(json, r);
        if (r >= json.size() || json[r] != ':') continue;
        ++r;
        SkipWs(json, r);
        return r;
    }
}
static std::string JsonGetString(const std::string& json, const char* key) {
    size_t p = FindKey(json, key);
    return p == std::string::npos ? "" : JsonReadString(json, p);
}
static int JsonGetInt(const std::string& json, const char* key) {
    size_t p = FindKey(json, key);
    return p == std::string::npos ? 0 : std::atoi(json.c_str() + p);
}
/* 支持 true/false 与 1/0 两种写法 */
static int JsonGetBool(const std::string& json, const char* key, int def) {
    size_t p = FindKey(json, key);
    if (p == std::string::npos) return def;
    if (json.compare(p, 4, "true") == 0) return 1;
    if (json.compare(p, 5, "false") == 0) return 0;
    return std::atoi(json.c_str() + p) ? 1 : 0;
}
static std::string JsonEscape(const std::string& s) {
    std::string out;
    for (char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out += c; break;
        }
    }
    return out;
}

/* ---------------- 前端消息分发 ---------------- */
static void DispatchApiTask(ApiTask&& t) {
    /* 日志分级：默认只记接口名与大小，参数内容不落盘（避免账号密码进日志）。
       调 SW_SetOption("apiLog", 2) 才会附带 200 字节预览用于排查。 */
    const int lvl = g_apiLogLevel.load();
    if (lvl > 0) {
        std::string line = "e2h api callId=" + std::to_string(t.contextId) +
            " name=[" + t.apiName + "] callback=[" + t.callbackName +
            "] size=" + std::to_string(t.paramsJson.size());
        if (lvl >= 2 && !t.paramsJson.empty()) {
            size_t cut = (std::min)((size_t)200, t.paramsJson.size());
            /* 回退到 UTF-8 字符边界，避免日志里出现半个汉字 */
            while (cut > 0 && cut < t.paramsJson.size() &&
                   ((unsigned char)t.paramsJson[cut] & 0xC0) == 0x80) --cut;
            line += " params=[" + t.paramsJson.substr(0, cut);
            if (cut < t.paramsJson.size()) line += "...";
            line += "]";
        }
        ApiLog(line);
    }
    {
        std::lock_guard<std::mutex> lock(g_apiMutex);
        g_apiQueue.push_back(std::move(t));
    }
    if (g_msgWnd) PostMessage(g_msgWnd, WM_APP_API_DISPATCH, 0, 0);
}

/* 上行分片：首片带 api/callId/callback，后续片只带 seq/data/more。
   凑齐（more=false）后还原成一次普通派发。 */
static void HandleChunkMsg(const std::string& json) {
    std::string txId = JsonGetString(json, "txId");
    if (txId.empty()) return;
    const int seq = JsonGetInt(json, "seq");
    const int more = JsonGetBool(json, "more", 0);
    std::string data = JsonGetString(json, "data");

    bool ready = false;
    ApiTask t;
    {
        std::lock_guard<std::mutex> lock(g_chunkMutex);
        const unsigned long long now = GetTickCount64();
        /* 清理超时未完成的事务，防止内存泄漏 */
        for (auto it = g_chunkRx.begin(); it != g_chunkRx.end();) {
            if (now - it->second.stamp > CHUNK_TX_TIMEOUT_MS) it = g_chunkRx.erase(it);
            else ++it;
        }
        ChunkRx& rx = g_chunkRx[txId];
        if (seq == 0) {
            rx = ChunkRx();
            rx.contextId = JsonGetInt(json, "callId");
            rx.api = JsonGetString(json, "api");
            rx.callback = JsonGetString(json, "callback");
        }
        rx.stamp = now;
        if ((unsigned long long)rx.data.size() + data.size() > CHUNK_TX_MAX_BYTES) {
            ApiLog("chunk txId=" + txId + " EXCEED LIMIT, dropped");
            g_chunkRx.erase(txId);
            return;
        }
        rx.data += data;
        if (!more) {
            t.sessionId = g_sessionId.load();
            t.contextId = rx.contextId;
            t.apiName = rx.api;
            t.callbackName = rx.callback;
            t.paramsJson = std::move(rx.data);
            g_chunkRx.erase(txId);
            ready = true;
        }
    }
    if (ready) DispatchApiTask(std::move(t));
}

static void HandleWebMessage(const std::string& json) {
    if (JsonGetString(json, "dir") != "e2h") return;
    std::string type = JsonGetString(json, "type");

    if (type == "api") {
        ApiTask t;
        t.sessionId = g_sessionId.load();
        t.contextId = JsonGetInt(json, "callId");
        t.apiName = JsonGetString(json, "api");
        t.paramsJson = JsonGetString(json, "params");
        t.callbackName = JsonGetString(json, "callback");
        DispatchApiTask(std::move(t));
    } else if (type == "chunk") {
        HandleChunkMsg(json);
    } else if (type == "window") {
        std::string action = JsonGetString(json, "action");
        if (action == "close") SendMessage(g_hostWnd, WM_CLOSE, 0, 0);
        else if (action == "minimize") ShowWindow(g_hostWnd, SW_MINIMIZE);
        else if (action == "maximize") ShowWindow(g_hostWnd, IsZoomed(g_hostWnd) ? SW_RESTORE : SW_MAXIMIZE);
    }
}

/* ---------------- 下行分片：把大结果切开发给前端 ----------------
   result 超过阈值时按 UTF-8 字符边界切片（绝不切断多字节字符），
   每片带 seq/total/part，前端 bridge.js 自动拼装后一次性 resolve。
   小结果保持原来的单条格式，旧页面无感知。 */
static void PostCallbackToWebView(const CbTask& t) {
    if (!g_webview) return;

    size_t chunk = 0;
    {
        std::lock_guard<std::mutex> lock(g_chunkCfgMutex);
        chunk = g_chunkSize > 0 ? (size_t)g_chunkSize : 0;
    }

    /* 未开启分片 或 结果本身不大：走原格式 */
    if (chunk == 0 || t.resultJson.size() <= chunk) {
        std::string json = "{\"dir\":\"h2e\",\"type\":\"callback\",\"callId\":"
            + std::to_string(t.contextId)
            + ",\"callback\":\"" + JsonEscape(t.callbackName)
            + "\",\"result\":\"" + JsonEscape(t.resultJson) + "\"}";
        g_webview->PostWebMessageAsJson(Utf8ToWide(json).c_str());
        return;
    }

    /* 切片，结束位置回退到 UTF-8 字符起始字节 */
    std::vector<std::string> parts;
    const std::string& r = t.resultJson;
    size_t p = 0;
    while (p < r.size()) {
        size_t n = (std::min)(chunk, r.size() - p);
        while (n > 0 && (p + n) < r.size() && ((unsigned char)r[p + n] & 0xC0) == 0x80) --n;
        if (n == 0) n = 1;   /* 极端保护，避免死循环 */
        parts.push_back(r.substr(p, n));
        p += n;
    }
    const std::string total = std::to_string(parts.size());
    for (size_t i = 0; i < parts.size(); ++i) {
        std::string json = "{\"dir\":\"h2e\",\"type\":\"callback\",\"callId\":"
            + std::to_string(t.contextId)
            + ",\"callback\":\"" + JsonEscape(t.callbackName) + "\""
            + ",\"seq\":" + std::to_string(i)
            + ",\"total\":" + total
            + ",\"part\":\"" + JsonEscape(parts[i]) + "\"}";
        g_webview->PostWebMessageAsJson(Utf8ToWide(json).c_str());
    }
}

/* ---------------- 隐藏消息窗口：保证 UI 线程执行 ---------------- */
static LRESULT CALLBACK MsgWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_APP_APPLY_CONFIG) {
        ApplyConfigToWebView();
        return 0;
    }
    if (m == WM_APP_RUN_UI) {
        std::deque<UiCmd> batch;
        {
            std::lock_guard<std::mutex> lock(g_uiMutex);
            batch.swap(g_uiQueue);
        }
        for (const auto& c : batch) {
            if (c.kind == UI_EXEC_SCRIPT) {
                if (g_webview) g_webview->ExecuteScript(c.text.c_str(), nullptr);
            } else if (c.kind == UI_NAVIGATE) {
                if (g_webview) g_webview->Navigate(c.text.c_str());
            } else {
                if (g_controller) g_controller->put_Bounds(c.rc);
            }
        }
        return 0;
    }
    if (m == WM_APP_API_DISPATCH) {
        ApiTask t;
        {
            std::lock_guard<std::mutex> lock(g_apiMutex);
            if (g_apiQueue.empty()) return 0;
            t = std::move(g_apiQueue.front());
            g_apiQueue.pop_front();
        }
        if (g_dispatcher) {
            std::string api = Utf8ToGbk(t.apiName);
            std::string params = Utf8ToGbk(t.paramsJson);
            std::string cb = Utf8ToGbk(t.callbackName);
            g_dispatcher(t.sessionId, t.contextId, api.c_str(), params.c_str(), cb.c_str());
        }
        return 0;
    }
    if (m == WM_APP_FLUSH_CALLBACK) {
        std::deque<CbTask> batch;
        {
            std::lock_guard<std::mutex> lock(g_cbMutex);
            batch.swap(g_cbQueue);
        }
        for (const auto& t : batch) PostCallbackToWebView(t);
        return 0;
    }
    return DefWindowProc(h, m, w, l);
}
static bool CreateMsgWindow() {
    WNDCLASSEX wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MsgWndProc;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.lpszClassName = L"WebView2BridgeMsgWnd";
    if (!RegisterClassEx(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    g_msgWnd = CreateWindowEx(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    return g_msgWnd != nullptr;
}

/* ============================================================
 * 手写 COM 回调类（不依赖 WRL::Callback，兼容新版纯 C 的 WebView2.h）
 * ============================================================ */
class WebMessageHandler : public ICoreWebView2WebMessageReceivedEventHandler {
    LONG ref_;
public:
    WebMessageHandler() : ref_(1) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2WebMessageReceivedEventHandler) {
            *ppv = static_cast<ICoreWebView2WebMessageReceivedEventHandler*>(this);
            AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) override {
        LPWSTR json = nullptr;
        if (SUCCEEDED(args->get_WebMessageAsJson(&json)) && json) {
            HandleWebMessage(WideToUtf8(json));
            CoTaskMemFree(json);
        }
        return S_OK;
    }
};

/* 资源包请求拦截：把 https://app.local/xxx 交给内存包处理 */
class WebResourceHandler : public ICoreWebView2WebResourceRequestedEventHandler {
    LONG ref_;
public:
    WebResourceHandler() : ref_(1) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2WebResourceRequestedEventHandler) {
            *ppv = static_cast<ICoreWebView2WebResourceRequestedEventHandler*>(this);
            AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) override {
        if (!args) return S_OK;
        ICoreWebView2WebResourceRequest* req = nullptr;
        if (FAILED(args->get_Request(&req)) || !req) return S_OK;
        LPWSTR uri = nullptr;
        if (SUCCEEDED(req->get_Uri(&uri)) && uri) {
            ServePackResource(args, uri);
            CoTaskMemFree(uri);
        }
        req->Release();
        return S_OK;
    }
};

/* 把当前配置应用到 WebView2（在 UI 线程调用）。
   接口归属（按 NuGet WebView2.h）：
     ICoreWebView2Settings   : devTools/statusBar/scriptDialogs/contextMenus/zoomControl
     ICoreWebView2Settings2  : userAgent
     ICoreWebView2Settings3  : browserAcceleratorKeys                                   */
static void ApplyConfigToWebView() {
    if (!g_webview) return;
    ICoreWebView2Settings* settings = nullptr;
    if (FAILED(g_webview->get_Settings(&settings)) || !settings) return;

    BridgeConfig cfg;
    { std::lock_guard<std::mutex> lock(g_configMutex); cfg = g_config; }

    /* 基础设置接口：绝大多数开关都在这里 */
    if (cfg.devTools >= 0)       settings->put_AreDevToolsEnabled(cfg.devTools ? TRUE : FALSE);
    if (cfg.statusBar >= 0)      settings->put_IsStatusBarEnabled(cfg.statusBar ? TRUE : FALSE);
    if (cfg.scriptDialogs >= 0)  settings->put_AreDefaultScriptDialogsEnabled(cfg.scriptDialogs ? TRUE : FALSE);
    if (cfg.contextMenu >= 0)    settings->put_AreDefaultContextMenusEnabled(cfg.contextMenu ? TRUE : FALSE);
    if (cfg.zoom >= 0)           settings->put_IsZoomControlEnabled(cfg.zoom ? TRUE : FALSE);

    /* 自定义 UA 在 Settings2 */
    if (!cfg.userAgent.empty()) {
        ICoreWebView2Settings2* s2 = nullptr;
        if (SUCCEEDED(settings->QueryInterface(IID_ICoreWebView2Settings2, (void**)&s2)) && s2) {
            s2->put_UserAgent(cfg.userAgent.c_str());
            s2->Release();
        }
    }
    /* 浏览器快捷键在 Settings3 */
    if (cfg.acceleratorKeys >= 0) {
        ICoreWebView2Settings3* s3 = nullptr;
        if (SUCCEEDED(settings->QueryInterface(IID_ICoreWebView2Settings3, (void**)&s3)) && s3) {
            s3->put_AreBrowserAcceleratorKeysEnabled(cfg.acceleratorKeys ? TRUE : FALSE);
            s3->Release();
        }
    }
    settings->Release();
}

class ControllerCompletedHandler : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
    LONG ref_;
public:
    ControllerCompletedHandler() : ref_(1) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler) {
            *ppv = static_cast<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler*>(this);
            AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT result, ICoreWebView2Controller* ctrl) override {
        if (FAILED(result) || !ctrl) return result;
        g_controller = ctrl;
        ctrl->AddRef();
        ctrl->get_CoreWebView2(&g_webview);
        if (g_webview) {
            WebMessageHandler* h = new WebMessageHandler();
            g_webview->add_WebMessageReceived(h, &g_msgToken);
            h->Release();
            RECT rc = {};
            GetClientRect(g_hostWnd, &rc);
            g_controller->put_Bounds(rc);
            ApplyConfigToWebView();

            /* 已加载资源包：把 app.local 的请求全部交给内存包处理。
               必须在 Navigate 之前注册，否则首页请求会打不到。 */
            if (g_packReady.load()) {
                g_webview->AddWebResourceRequestedFilter(
                    PACK_FILTER, COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
                WebResourceHandler* rh = new WebResourceHandler();
                g_webview->add_WebResourceRequested(rh, &g_resToken);
                rh->Release();
            }

            g_webview->Navigate(g_startUrl.c_str());
            g_ready = true;
        }
        return S_OK;
    }
};

/* ---------- EnvironmentOptions：显式传启动参数给 WebView2 ----------
   新版 WebView2（~120+）会忽略 WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS 环境变量，
   必须通过 ICoreWebView2EnvironmentOptions::put_AdditionalBrowserArguments 显式传。
   手写 COM 实现（零 WRL 依赖），只实现 AdditionalBrowserArguments，其余返回默认值。 */
/* COM 字符串必须返回 CoTaskMemAlloc 分配的空串，不能返回 nullptr，
   否则 WebView2 Loader 调用 wcslen 时会崩或返回 E_INVALIDARG 导致初始化失败。 */
static LPWSTR AllocComString(const std::wstring& s) {
    /* 与官方 AutoCoMemString::Copy() 一致：未设置的字符串返回 nullptr + S_OK。
       返回空串 L"" 会让 Loader 解析 TargetCompatibleBrowserVersion 失败 (E_INVALIDARG)。 */
    if (s.empty()) return nullptr;
    LPWSTR p = (LPWSTR)CoTaskMemAlloc((s.size() + 1) * sizeof(wchar_t));
    if (p) memcpy(p, s.c_str(), (s.size() + 1) * sizeof(wchar_t));
    return p;
}

/* COM 调用日志：记录 Loader 到底调用了哪些方法，便于定位 E_INVALIDARG */
static void ComLog(const wchar_t* msg) {
    if (g_diagDir.empty()) return;
    std::wstring p = g_diagDir + L"\\sw_com_log.txt";
    FILE* f = _wfopen(p.c_str(), L"a");
    if (f) { fwprintf(f, L"%s\n", msg); fclose(f); }
}

class EnvOptions : public ICoreWebView2EnvironmentOptions {
    LONG ref_;
    std::wstring args_;        /* 真正存储，put/get 一致 */
    std::wstring language_;
    std::wstring version_;
public:
    EnvOptions() : ref_(1) {
        std::lock_guard<std::mutex> lock(g_browserArgsMutex);
        args_ = g_browserArgs;
        /* Loader 会解析该版本号，必须合法。用较低版本兼容几乎所有 Runtime。
           官方默认值为 SDK 对应版本（如 158.x），此处取更保守的 100.x。 */
        version_ = L"100.0.1185.39";
        ComLog(L"EnvOptions constructed with args");
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown) {
            *ppv = static_cast<IUnknown*>(this); AddRef(); return S_OK;
        }
        if (riid == IID_ICoreWebView2EnvironmentOptions) {
            *ppv = static_cast<ICoreWebView2EnvironmentOptions*>(this); AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE get_AdditionalBrowserArguments(LPWSTR* value) override {
        ComLog(L"get_AdditionalBrowserArguments");
        if (!value) return E_POINTER;
        *value = AllocComString(args_);
        return S_OK;   /* 未设置时返回 nullptr+S_OK，与官方一致 */
    }
    HRESULT STDMETHODCALLTYPE put_AdditionalBrowserArguments(LPCWSTR value) override {
        ComLog(value ? L"put_AdditionalBrowserArguments" : L"put_AdditionalBrowserArguments(NULL)");
        args_ = value ? value : L"";   /* 真正存储，保证 put/get 一致 */
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Language(LPWSTR* value) override {
        ComLog(L"get_Language");
        if (!value) return E_POINTER;
        *value = AllocComString(language_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_Language(LPCWSTR value) override {
        language_ = value ? value : L""; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_TargetCompatibleBrowserVersion(LPWSTR* value) override {
        ComLog(L"get_TargetCompatibleBrowserVersion");
        if (!value) return E_POINTER;
        *value = AllocComString(version_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_TargetCompatibleBrowserVersion(LPCWSTR value) override {
        version_ = value ? value : L""; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_AllowSingleSignOnUsingOSPrimaryAccount(BOOL* allow) override {
        if (!allow) return E_POINTER;
        *allow = FALSE; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_AllowSingleSignOnUsingOSPrimaryAccount(BOOL) override { return S_OK; }
};

class EnvCompletedHandler : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
    LONG ref_;
public:
    EnvCompletedHandler() : ref_(1) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler) {
            *ppv = static_cast<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*>(this);
            AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT result, ICoreWebView2Environment* env) override {
        if (FAILED(result) || !env) return result;
        g_env = env;
        env->AddRef();
        ControllerCompletedHandler* h = new ControllerCompletedHandler();
        HRESULT hr = env->CreateCoreWebView2Controller(g_hostWnd, h);
        h->Release();
        return hr;
    }
};

/* ---------------- 导出函数 ---------------- */
BRIDGE_API int BRIDGE_CALL SW_Init(HWND hostWnd, const char* userDataDirGbk, const char* startUrlGbk) {
    if (!hostWnd || !IsWindow(hostWnd)) return 0;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    g_hostWnd = hostWnd;
    g_uiThreadId = GetCurrentThreadId();   /* SW_Init 必须在宿主 UI 线程调用 */
    std::wstring udf = Utf8ToWide(GbkToUtf8(userDataDirGbk ? userDataDirGbk : ""));
    g_startUrl = Utf8ToWide(GbkToUtf8(startUrlGbk ? startUrlGbk : ""));

    /* 已加载资源包时，若起始地址是空或是 file:// 本地路径，
       自动改走虚拟主机 —— 这样旧代码不用改 startUrl 就能切到包模式。 */
    if (g_packReady.load() &&
        (g_startUrl.empty() || g_startUrl.rfind(L"file:", 0) == 0)) {
        g_startUrl = PACK_ORIGIN L"index.html";
    }
    if (!udf.empty()) CreateDirectoryW(udf.c_str(), nullptr);
    g_diagDir = udf;
    if (!udf.empty()) {
        std::wstring logp = udf + L"\\sw_com_log.txt";
        FILE* f = _wfopen(logp.c_str(), L"w");   /* 清空旧日志 */
        if (f) fclose(f);
        if (g_apiLogLevel.load() > 0) {
            std::wstring aplog = udf + L"\\sw_api_log.txt";
            FILE* f2 = _wfopen(aplog.c_str(), L"w"); /* 清空旧 API 日志 */
            if (f2) fclose(f2);
        }
    }
    if (!CreateMsgWindow()) return 0;

    /* 发布态兜底：把误加的调试参数从启动参数里剔除 */
    if (g_devMode.load() == 0) {
        std::lock_guard<std::mutex> lock(g_browserArgsMutex);
        g_browserArgs = StripDebugArgs(g_browserArgs);
    }

    /* 环境级参数（调试端口/代理/自定义参数）必须在创建环境时传入。
       新版 WebView2 忽略环境变量，改用 ICoreWebView2EnvironmentOptions 显式传参。
       同时保留环境变量设置，兼容旧版 WebView2。 */
    {
        std::lock_guard<std::mutex> lock(g_browserArgsMutex);
        if (!g_browserArgs.empty())
            SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", g_browserArgs.c_str());
        else
            SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", nullptr);
    }

    /* 诊断：把实际传给 WebView2 的参数写进文件，方便排查 */
    {
        std::wstring diag = udf + L"\\sw_init_args.txt";
        FILE* f = _wfopen(diag.c_str(), L"w");
        if (f) {
            std::lock_guard<std::mutex> lock(g_browserArgsMutex);
            fwprintf(f, L"ARGS=[%s]\n", g_browserArgs.c_str());
            fclose(f);
        }
    }

    /* 用自定义 options 显式传参。若失败（某些 WebView2 版本对 options 苛刻），
       自动回退到 nullptr options + 环境变量，保证程序一定能初始化成功。 */
    EnvOptions* options = new EnvOptions();   /* 故意不 Release：Loader 会长期持有 */
    EnvCompletedHandler* handler = new EnvCompletedHandler();
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, udf.empty() ? nullptr : udf.c_str(), options, handler);
    handler->Release();
    HRESULT optionsHr = hr;   /* 记录 options 方式的结果 */

    if (FAILED(hr)) {
        /* 回退：不传 options，仅靠环境变量（旧方式，兼容性最好） */
        handler = new EnvCompletedHandler();
        hr = CreateCoreWebView2EnvironmentWithOptions(
            nullptr, udf.empty() ? nullptr : udf.c_str(), nullptr, handler);
        handler->Release();
    }

    /* 诊断：记录 options 结果与最终结果 */
    if (!udf.empty()) {
        std::wstring diag = udf + L"\\sw_init_error.txt";
        FILE* f = _wfopen(diag.c_str(), L"w");
        if (f) {
            fwprintf(f, L"OPTIONS_HR=0x%08X FINAL_HR=0x%08X\n",
                     (unsigned)optionsHr, (unsigned)hr);
            fclose(f);
        }
    }
    return SUCCEEDED(hr) ? 1 : 0;
}

BRIDGE_API void BRIDGE_CALL SW_SetDispatcher(ApiDispatcher dispatcher) {
    g_dispatcher = dispatcher;
}

BRIDGE_API void BRIDGE_CALL SW_Callback(int sessionId, int contextId, const char* callbackName, const char* resultJson) {
    if (!callbackName || !resultJson) return;
    CbTask t;
    t.sessionId = sessionId;
    t.contextId = contextId;
    t.callbackName = GbkToUtf8(callbackName);
    t.resultJson = GbkToUtf8(resultJson);
    {
        std::lock_guard<std::mutex> lock(g_cbMutex);
        g_cbQueue.push_back(std::move(t));
    }
    if (g_msgWnd) PostMessage(g_msgWnd, WM_APP_FLUSH_CALLBACK, 0, 0);
}

/* 把 UI 操作入队并投递到 UI 线程执行（任意线程可安全调用） */
static void PostUiCmd(UiCmd&& c) {
    {
        std::lock_guard<std::mutex> lock(g_uiMutex);
        g_uiQueue.push_back(std::move(c));
    }
    if (g_msgWnd) PostMessage(g_msgWnd, WM_APP_RUN_UI, 0, 0);
}

BRIDGE_API void BRIDGE_CALL SW_ExecuteScript(const char* scriptGbk) {
    if (!scriptGbk) return;
    UiCmd c;
    c.kind = UI_EXEC_SCRIPT;
    c.text = Utf8ToWide(GbkToUtf8(scriptGbk));
    PostUiCmd(std::move(c));
}

BRIDGE_API void BRIDGE_CALL SW_Navigate(const char* urlGbk) {
    if (!urlGbk) return;
    UiCmd c;
    c.kind = UI_NAVIGATE;
    c.text = Utf8ToWide(GbkToUtf8(urlGbk));
    PostUiCmd(std::move(c));
}

BRIDGE_API void BRIDGE_CALL SW_Resize(int x, int y, int width, int height) {
    UiCmd c;
    c.kind = UI_RESIZE;
    c.rc.left = x; c.rc.top = y; c.rc.right = x + width; c.rc.bottom = y + height;
    PostUiCmd(std::move(c));
}

BRIDGE_API int BRIDGE_CALL SW_IsReady() {
    return g_ready.load() ? 1 : 0;
}

/* 返回 DLL 版本号，用于确认加载的是否为最新版（当前 400 = 4.0.0） */
BRIDGE_API int BRIDGE_CALL SW_GetVersion() {
    return BRIDGE_VERSION;
}

/* 设置分片阈值（单位 KB）。默认 128。
   传 0 关闭分片（整包直发，大消息会明显卡 UI，仅用于排障）。 */
BRIDGE_API void BRIDGE_CALL SW_SetChunkSize(int kb) {
    std::lock_guard<std::mutex> lock(g_chunkCfgMutex);
    g_chunkSize = kb <= 0 ? 0 : kb * 1024;
}

/* ---------- 资源包 ---------- */

/* 从文件加载 .wvpk 包（必须在 SW_Init 之前调用）。成功返回 1。
   加载后整个包常驻内存，之后磁盘上的包文件即使被删除/替换也不影响运行。 */
BRIDGE_API int BRIDGE_CALL SW_LoadPack(const char* packPathGbk) {
    if (!packPathGbk || !packPathGbk[0]) return 0;
    std::vector<unsigned char> buf;
    if (!ReadFileAll(Utf8ToWide(GbkToUtf8(packPathGbk)), buf)) return 0;
    if (!ParsePack(buf.data(), buf.size())) return 0;
    if (g_startUrl.empty()) g_startUrl = PACK_ORIGIN L"index.html";
    return 1;
}

/* 直接从内存加载包（易语言把字节集存在变量里时用这个）。
   DLL 声明把第一个参数写成「字节集型」，易语言会自动传字节集数据首地址，
   不要用 取变量数据地址()——它只接受变量，对资源常量会报 10051。
   size 为字节数。必须是 SW_Init 之前调用；内部会完整复制一份，局部变量可安全释放。 */
BRIDGE_API int BRIDGE_CALL SW_LoadPackFromMemory(const void* data, int size) {
    if (!data || size <= 0) return 0;
    if (!ParsePack((const unsigned char*)data, (size_t)size)) return 0;
    if (g_startUrl.empty()) g_startUrl = PACK_ORIGIN L"index.html";
    return 1;
}

/* 是否已加载资源包（1 = 是） */
BRIDGE_API int BRIDGE_CALL SW_PackReady() {
    return g_packReady.load() ? 1 : 0;
}

/* 设置 .wvpk v2 加密包的解密密钥（须在 SW_LoadPack / SW_LoadPackFromMemory 之前调用）。
   不调用则使用内置默认密钥。密钥建议只用 ASCII 字符，打包工具与此处必须完全一致；
   密钥不匹配时加载函数返回 0。 */
BRIDGE_API void BRIDGE_CALL SW_SetPackKey(const char* key) {
    if (!key || !key[0]) return;
    std::lock_guard<std::mutex> lock(g_packMutex);
    g_packKey = key;
}

/* 单项配置：name 为 ASCII 选项名（不区分大小写），value 0/1
 *   额外支持 "apiLog"：0=关闭 1=精简（默认）2=含参数预览 */
BRIDGE_API void BRIDGE_CALL SW_SetOption(const char* nameGbk, int value) {
    if (!nameGbk) return;
    std::string name = GbkToUtf8(nameGbk);
    for (auto& c : name) if (c >= 'A' && c <= 'Z') c += 32;

    /* apiLog 是 0/1/2 三档，不走 0/1 归一化 */
    if (name == "apilog") {
        g_apiLogLevel = value < 0 ? 0 : (value > 2 ? 2 : value);
        return;
    }

    int v = value ? 1 : 0;
    {
        std::lock_guard<std::mutex> lock(g_configMutex);
        if (name == "contextmenu")     g_config.contextMenu = v;
        else if (name == "devtools")   g_config.devTools = v;
        else if (name == "acceleratorkeys") g_config.acceleratorKeys = v;
        else if (name == "zoom")       g_config.zoom = v;
        else if (name == "statusbar")  g_config.statusBar = v;
        else if (name == "scriptdialogs") g_config.scriptDialogs = v;
        else return;
    }
    if (g_ready && g_msgWnd) PostMessage(g_msgWnd, WM_APP_APPLY_CONFIG, 0, 0);
}

/* 开发模式总开关（建议在 SW_Init 之前调用一次）
 *   SW_SetDevMode(1)  开发态：不做任何限制，调试端口/开发者工具照常可用
 *   SW_SetDevMode(0)  发布态：
 *        - 调试端口参数不进入浏览器进程（即使之前调过 SW_SetDebugPort）
 *        - 禁用开发者工具（F12 / 右键"检查"）
 *        - 禁用浏览器快捷键（防 Ctrl+Shift+I 绕过）
 *        - 诊断日志降为精简，参数内容不落盘
 * 不调用本函数时保持原有行为（向后兼容）。 */
BRIDGE_API void BRIDGE_CALL SW_SetDevMode(int enable) {
    const bool dev = enable != 0;
    g_devMode = dev ? 1 : 0;
    if (!dev) {
        {
            std::lock_guard<std::mutex> lock(g_configMutex);
            g_config.devTools = 0;
            g_config.acceleratorKeys = 0;
        }
        if (g_apiLogLevel.load() > 1) g_apiLogLevel = 1;
    }
    if (g_ready && g_msgWnd) PostMessage(g_msgWnd, WM_APP_APPLY_CONFIG, 0, 0);
}

/* 批量配置：JSON 文本（GBK），字段同 SW_SetOption，另可含 userAgent */
BRIDGE_API void BRIDGE_CALL SW_SetConfig(const char* configJsonGbk) {
    if (!configJsonGbk) return;
    std::string json = GbkToUtf8(configJsonGbk);
    {
        std::lock_guard<std::mutex> lock(g_configMutex);
        g_config.contextMenu     = JsonGetBool(json, "contextMenu",     g_config.contextMenu);
        g_config.devTools        = JsonGetBool(json, "devTools",        g_config.devTools);
        g_config.acceleratorKeys = JsonGetBool(json, "acceleratorKeys", g_config.acceleratorKeys);
        g_config.zoom            = JsonGetBool(json, "zoom",            g_config.zoom);
        g_config.statusBar       = JsonGetBool(json, "statusBar",       g_config.statusBar);
        g_config.scriptDialogs   = JsonGetBool(json, "scriptDialogs",   g_config.scriptDialogs);
        std::string ua = JsonGetString(json, "userAgent");
        if (!ua.empty()) g_config.userAgent = Utf8ToWide(ua);
    }
    if (g_ready && g_msgWnd) PostMessage(g_msgWnd, WM_APP_APPLY_CONFIG, 0, 0);
}

/* ---------- 环境级配置导出（必须在 SW_Init 之前调用） ---------- */

/* 开启 CDP 远程调试端口。WebView2 要求配合 --remote-allow-origins=* 才允许外部连接。
   发布态（SW_SetDevMode(0)）下直接忽略，避免误在客户机上留后门。 */
BRIDGE_API void BRIDGE_CALL SW_SetDebugPort(int port) {
    if (port <= 0 || port > 65535) return;
    if (g_devMode.load() == 0) return;   /* 发布态：拒绝开启调试端口 */
    AppendBrowserArg(L"--remote-debugging-port=" + std::to_wstring(port));
    AppendBrowserArg(L"--remote-allow-origins=*");
}

/* 设置代理：如 http://127.0.0.1:7890 或 socks5://127.0.0.1:1080 */
BRIDGE_API void BRIDGE_CALL SW_SetProxy(const char* proxyUrlGbk) {
    if (!proxyUrlGbk || !proxyUrlGbk[0]) return;
    std::wstring url = Utf8ToWide(GbkToUtf8(proxyUrlGbk));
    AppendBrowserArg(L"--proxy-server=" + url);
}

/* 高级：直接追加任意 Chromium 命令行参数（空格分隔） */
BRIDGE_API void BRIDGE_CALL SW_SetBrowserArgs(const char* extraArgsGbk) {
    if (!extraArgsGbk || !extraArgsGbk[0]) return;
    AppendBrowserArg(Utf8ToWide(GbkToUtf8(extraArgsGbk)));
}

BRIDGE_API void BRIDGE_CALL SW_Shutdown() {
    g_ready = false;

    /* 先停止派发，再等队列消化完，避免释放 COM 对象时还有回调在跑（悬垂崩溃）。
       若在 UI 线程调用，等待会阻塞派发本身，因此直接丢弃未处理任务。 */
    const bool onUiThread = (g_uiThreadId != 0 && GetCurrentThreadId() == g_uiThreadId);
    if (!onUiThread) {
        for (int i = 0; i < 300; ++i) {          /* 最多等 3 秒 */
            bool empty;
            {
                std::lock_guard<std::mutex> lock(g_apiMutex);
                empty = g_apiQueue.empty();
            }
            if (empty) {
                std::lock_guard<std::mutex> lock(g_cbMutex);
                empty = g_cbQueue.empty();
            }
            if (empty) break;
            Sleep(10);
        }
    }
    g_dispatcher = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_apiMutex);
        g_apiQueue.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_cbMutex);
        g_cbQueue.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_chunkMutex);
        g_chunkRx.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_uiMutex);
        g_uiQueue.clear();
    }

    if (g_webview) { g_webview->Release(); g_webview = nullptr; }
    if (g_controller) { g_controller->Release(); g_controller = nullptr; }
    if (g_env) { g_env->Release(); g_env = nullptr; }
    if (g_msgWnd) { DestroyWindow(g_msgWnd); g_msgWnd = nullptr; }
}
