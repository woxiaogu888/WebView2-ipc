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
/* v4.3：CDP 局域网网关用 Winsock2。必须在 windows.h 之前包含，
   编译选项已有 WIN32_LEAN_AND_MEAN，windows.h 不会再拉入旧版 winsock.h。 */
#include <winsock2.h>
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
#include <cctype>      /* v4.3.1：Cookie 串 URL 解码 / HTTP-date 解析 */
#include <ctime>
#include <thread>      /* v4.3：CDP 网关独立线程 */

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "gdi32.lib")   /* v4.1 标题栏自绘：GDI 对象/双缓冲 */
#pragma comment(lib, "ws2_32.lib")  /* v4.3：CDP 局域网网关（pragma 内嵌，无需改 workflow 链接行） */

#define WM_APP_API_DISPATCH    (WM_APP + 1)
#define WM_APP_FLUSH_CALLBACK  (WM_APP + 2)
#define WM_APP_APPLY_CONFIG    (WM_APP + 3)
#define WM_APP_RUN_UI          (WM_APP + 4)
#define WM_APP_WINDOW_CMD      (WM_APP + 5)
#define WM_APP_APPLY_RADIUS    (WM_APP + 6)

/* 版本号：主*10000 + 次*100 + 修，易语言侧可用 SW_GetVersion() 确认加载的是哪一版
   4.0.0 = 400（分片传输 / 前端超时 / 线程安全导出 / Shutdown 等待）
   4.0.1 = 401（日志脱敏 + SW_SetDevMode 发布加固）
   4.0.2 = 402（.wvpk 资源包：内存加载，源码不落地）
   4.0.3 = 403（.wvpk v2 加密包：RC4 解密后按 v1 解析，兼容旧明文包）
   4.1.0 = 410（内置标题栏：图标/标题/最小化/最大化/关闭/拖拽，网页零改动）
   4.1.1 = 411（窗口圆角：Win11 DWM 合成层圆角 / Win10 RGN 回退 + 标题栏上圆角）
   4.2.0 = 420（图标左边距可配 + 内存字节集图标 + 可选内置地址栏，颜色/高度可自定义）
   4.2.1 = 421（修复圆角白边：标题栏不再单独裁 RGN + DWM 边框色可配 + 缝隙填充）
   4.2.2 = 422（标题栏底部分隔线默认关闭且可配；前端细窄浅色滚动条）
   4.3.0 = 430（CDP 局域网网关 / 浏览器指纹 / 启动前预设 Cookie）
   4.3.1 = 431（Cookie 支持 JSON 对象/数组 + URL/Cookie 字符串两种格式）
   4.3.2 = 432（Cookie 空 domain 自动从起始 URL 推导 + 属性回填 + 写入诊断日志）
   4.3.3 = 433（多实例 CDP 隔离：内部调试端口按对外端口唯一推导 + 创建环境前占用探测，
                 禁止所有实例共用 9233；增加 sw_instance.txt 实例诊断） */
#define BRIDGE_VERSION 433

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

/* ---------------- 内置标题栏（v4.1） ----------------
   参考 JadeView 的 custom titlebar 思路：宿主窗口去掉系统标题栏，
   DLL 在客户区顶部画一条原生自绘标题栏，WebView2 的 Bounds 自动下移。
   网页完全不用写标题栏代码，也不存在"页面还没加载完标题栏就没了"的问题。 */
struct TitleBarCfg {
    int  height = 36;          /* 逻辑像素，按窗口 DPI 自动缩放 */
    int  btnWidth = 46;
    int  iconSize = 18;
    int  fontSize = 13;
    int  padLeft = 12;         /* 左内边距（图标/标题起点） */
    int  iconPadLeft = -1;     /* v4.2：图标单独左边距，-1 = 跟随 padLeft */
    int  titlePadLeft = 10;    /* v4.2：图标与标题文字之间的间距 */
    bool showMin = true;
    bool showMax = true;
    bool showClose = true;
    COLORREF bg = RGB(246, 246, 247);
    COLORREF fg = RGB(38, 38, 40);
    COLORREF hover = RGB(226, 227, 230);
    COLORREF closeHover = RGB(232, 17, 35);
    COLORREF border = RGB(214, 215, 219);
    /* v4.2.2：标题栏底部分隔线默认关闭（用户反馈"去掉吧"），
       需要时样式里 showBottomBorder=1 恢复，粗细用 bottomBorderHeight。 */
    bool showBottomBorder = false;
    int  bottomBorderHeight = 1;
    std::wstring font = L"Microsoft YaHei UI";

    /* v4.2 内置地址栏（默认不显示）：显示当前 URL，可输入回车导航 */
    bool showAddress = false;
    int  addressWidth = 260;   /* 逻辑像素；0 = 占满标题文字右侧到按钮之间的剩余空间 */
    int  addressHeight = 26;
    int  addressRadius = 8;
    int  addressFontSize = 12;
    int  addressPadLeft = 10;
    COLORREF addressBg = RGB(255, 255, 255);
    COLORREF addressFg = RGB(88, 88, 92);
};
static TitleBarCfg  g_tbCfg;
static HWND         g_tbWnd = nullptr;
static HICON        g_tbIcon = nullptr;
static std::wstring g_tbTitle;
static bool         g_tbEnabled = false;
static int          g_tbHot = -1;        /* 0=min 1=max 2=close */
static int          g_tbPressed = -1;
static WNDPROC      g_oldHostProc = nullptr;
static int          g_tbDpi = 96;
static HWND         g_rootWnd = nullptr;   /* 真正的顶层窗口：g_hostWnd 可能只是画板 */

/* v4.1.1 窗口圆角：逻辑像素，按窗口 DPI 缩放；0 = 方角 */
static int          g_cornerRadius = 0;
static bool         g_useDwmCorner = false;   /* true = Win11 DWM 接管，不需要 RGN */
static WNDPROC      g_oldRootProc = nullptr;  /* 顶层窗口子类（尺寸变化重算 RGN） */

/* v4.2.1 圆角白边修复：
   ① Win11 的 DWM 圆角是系统固定 ≈8px，v4.2.0 额外给标题栏子窗口套的
      GDI RGN 圆角半径取用户 radius（如 12），多裁掉的月牙露出画板白底。
   ② 无边框窗口保留 WS_THICKFRAME 时，DWM 仍会画 1px 系统边框（浅色主题为白）。
   因此：DWM 路径下标题栏保持矩形；并把 DWM 边框色设成可配颜色。 */
static COLORREF     g_borderColor = RGB(246, 246, 247);
static bool         g_borderColorSet = false;  /* true = 用户显式指定，同时启用缝隙填充 */
static COLORREF EffectiveBorderColor() {
    return g_borderColorSet ? g_borderColor : g_tbCfg.bg;
}

/* v4.2 内置地址栏：Edit 子控件 + 自绘配色/圆角 */
static HWND         g_addrEdit = nullptr;
static WNDPROC      g_oldAddrProc = nullptr;
static HBRUSH       g_addrBrush = nullptr;
static COLORREF     g_addrBrushColor = RGB(255, 255, 255);
static HFONT        g_addrFont = nullptr;
static std::wstring g_addrText;              /* 自定义/初始地址文本（空 = 跟随 URL） */
static EventRegistrationToken g_srcToken;    /* SourceChanged 自动同步 URL */

/* 易语言常把"画板"句柄传给 SW_Init，窗口命令必须作用于顶层窗口，
   否则 ShowWindow / WM_CLOSE / HTCAPTION 拖拽全部无效。 */
static HWND TbRoot() { return g_rootWnd ? g_rootWnd : g_hostWnd; }

static void UpdateLayout(HWND host);               /* 前置声明 */
static void PostWindowCommand(int cmd);            /* 前置声明 */
static void DoWindowCommand(int cmd);              /* 前置声明 */
static int  TbScale(int v);                       /* 前置声明 */
static void ApplyWindowRadius();                   /* 前置声明：v4.1.1 圆角 */
static void ApplyTitleBarRegion(HWND tb);          /* 前置声明：v4.2.1 仅 Win10 裁上圆角 */
static void EnsureRootHook(HWND host, HWND root);  /* 前置声明 */
static RECT TbAddressRect(int W, int H);           /* 前置声明：v4.2 地址栏矩形 */
static void SyncAddressEdit(HWND tb);              /* 前置声明：创建/重排/销毁地址栏 */
static void SetAddressText(const std::wstring& t); /* 前置声明：设置地址栏文本 */
static HICON IconFromMemory(const void* data, int size);  /* 前置声明：字节集图标 */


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
static void ApplyConfigToWebView();      /* 前置声明：MsgWndProc 会用到 */
static void ApplyFingerprintToWebView(); /* v4.3 前置声明 */
static void ApplyCookiesToWebView();     /* v4.3 前置声明 */

/* ---------------- v4.3-a：CDP 局域网网关 ----------------
   Chromium 128+ / Edge 154 起已忽略 --remote-debugging-address=0.0.0.0，
   DevTools HTTP 服务永远只绑定 127.0.0.1。因此这里内置一个轻量 TCP 网关：
       0.0.0.0:<lanPort>  ->  127.0.0.1:<cdpPort>
   并把 /json/version、/json/list 响应体里的 127.0.0.1:<cdpPort>
   改写成客户端实际访问的 <host>:<lanPort>，否则局域网 DevTools
   会拿回去连自己机器上的 127.0.0.1。
   WebSocket（/devtools/ 下的连接）走纯字节双向转发，不解析协议。 */
static std::atomic<int>  g_cdpPort{ 0 };       /* SW_SetDebugPort 指定的内部端口 */
static std::atomic<int>  g_lanPort{ 0 };       /* 对外监听端口，0 = 不开启 */
static std::atomic<bool> g_gatewayStop{ false };
static SOCKET            g_gatewaySock = INVALID_SOCKET;
static std::thread*      g_gatewayThread = nullptr;
static std::mutex        g_gatewayMutex;
static std::wstring      g_gatewayDiag;        /* 诊断日志目录 */

/* ---------------- v4.3-b：浏览器指纹 ----------------
   由 SW_SetFingerprint 传入 JSON，生成一段在每个文档创建前注入的脚本，
   用 Object.defineProperty 覆盖 navigator / screen / Intl 等只读属性。
   UA 同时写回 g_config.userAgent（Settings2），保证 HTTP 请求头与
   navigator.userAgent 一致，避免指纹自相矛盾。 */
static std::mutex   g_fpMutex;
static std::string  g_fpJson;                  /* 原始 UTF-8 配置 */
static std::wstring g_fpScript;                /* 生成好的注入脚本 */

/* ---------------- v4.3-c：启动前预设 Cookie ----------------
   这些条目在 Controller 完成、Navigate 之前，通过 ICoreWebView2_2::
   get_CookieManager 同步写入，首页请求即可带上。 */
struct CookieSpec {
    std::wstring name, value, domain, path;
    double expires = -1.0;       /* -1 = 会话 Cookie（IsSession） */
    BOOL   httpOnly = FALSE;
    BOOL   secure = FALSE;
    int    sameSite = -1;        /* -1 = 不显式设置（WebView2 默认 Lax） */
};
struct CookieDelete { std::wstring name, domain, path; };
static std::mutex g_cookieMutex;
static std::vector<CookieSpec>   g_cookies;
static std::vector<CookieDelete> g_cookieDeletes;
static std::atomic<int> g_cookieClear{ 0 };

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

/* v4.3：统一（重新）设置调试参数，避免 SW_SetDebugPort / SW_SetRemoteDebug
   重复追加多个 --remote-debugging-port= 造成端口歧义。 */
static void SetDebugArgs(int port) {
    std::lock_guard<std::mutex> lock(g_browserArgsMutex);
    std::wstring out = StripDebugArgs(g_browserArgs);
    if (!out.empty()) out += L' ';
    out += L"--remote-debugging-port=" + std::to_wstring(port);
    out += L" --remote-allow-origins=*";
    g_browserArgs = out;
}

/* ---------------- v4.3.3：多实例 CDP 端口隔离 ----------------
   旧实现在宿主没调 SW_SetDebugPort 时把内部端口写死 9233，于是同时启动
   N 个终端就有 N 个实例都带 --remote-debugging-port=9233：只有第 1 个
   实例的 DevTools 监听成功，而 N 个局域网网关全部转发到 127.0.0.1:9233，
   /json 返回的 target 列表一模一样，CDP 注入全落进第 1 个窗口。
   现在：由对外端口确定性推导唯一内部端口 + 启动前 bind 探测 + 冲突顺延。 */
static int DeriveCdpPort(int lanPort) {
    /* 落在 30000..59999，与常见对外端口段(10000~29999)错开；
       lanPort 不同 -> 结果不同（除非正好相差 30000，由 PickFreeCdpPort 兜底）。*/
    int p = 30000 + (lanPort % 30000);
    if (p < 30000) p = 30000;
    if (p > 59999) p = 59999;
    if (p == lanPort) p = (p == 59999) ? 59998 : p + 1;
    return p;
}

/* 探测 127.0.0.1:p 能否 bind（DevTools 正是绑 loopback）。
   被占用则顺延到下一个空闲端口，绝不回退/复用已有端口。 */
static int PickFreeCdpPort(int prefer, int lanPort) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return prefer;
    int p = prefer;
    for (int i = 0; i < 256; ++i) {
        if (p < 30000 || p > 59999) p = 30000;
        if (p == lanPort) { ++p; continue; }
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return p;
        sockaddr_in a = {};
        a.sin_family = AF_INET;
        a.sin_port = htons((u_short)p);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int r = bind(s, (sockaddr*)&a, sizeof(a));
        closesocket(s);
        if (r == 0) return p;      /* 空闲，可用 */
        ++p;
    }
    return prefer;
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
enum UiCmdKind { UI_EXEC_SCRIPT, UI_NAVIGATE, UI_RESIZE, UI_APPLY_COOKIES };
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
        /* 窗口命令统一投递到 UI 线程执行，避免 WebMessage 回调里
           直接进入系统模态拖拽循环 / 同步销毁父窗口。 */
        std::string action = JsonGetString(json, "action");
        int cmd = -1;
        if      (action == "minimize") cmd = 0;
        else if (action == "maximize") cmd = 1;
        else if (action == "close")    cmd = 2;
        else if (action == "restore")  cmd = 3;
        else if (action == "drag")     cmd = 4;
        if (cmd >= 0) PostWindowCommand(cmd);
    } else if (type == "address") {
        /* v4.2：网页主动设置地址栏文本（传空串恢复自动跟随 URL） */
        SetAddressText(Utf8ToWide(JsonGetString(json, "text")));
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

/* ============================================================
 * 内置标题栏实现（v4.1）
 *   · 原生自绘子窗口，放在宿主窗口客户区顶部
 *   · 图标 / 标题文字 / 最小化 / 最大化(还原) / 关闭
 *   · 空白处拖拽移动窗口、双击切换最大化
 *   · 宿主窗口自动去掉系统标题栏，WebView2 Bounds 自动下移
 * ============================================================ */
#define TB_CLASS L"WebView2BridgeTitleBar"

static int TbScale(int v) { return MulDiv(v, g_tbDpi, 96); }

static int GetWindowDpiSafe(HWND h) {
    typedef UINT (WINAPI *Fn)(HWND);
    static Fn fn = reinterpret_cast<Fn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    UINT d = fn ? fn(h) : 96;
    return d ? (int)d : 96;
}

static int HexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static bool ParseHex2(const char* p, unsigned& v) {
    int a = HexVal(p[0]), b = HexVal(p[1]);
    if (a < 0 || b < 0) return false;
    v = (unsigned)(a * 16 + b);
    return true;
}
/* 支持 "#RRGGBB" 与 "#RGB"，纯手写解析，不依赖 sscanf_s */
static COLORREF ParseColor(const std::string& s, COLORREF def) {
    if (s.empty() || s[0] != '#') return def;
    unsigned r = 0, g = 0, b = 0;
    if (s.size() >= 7) {
        if (!ParseHex2(s.c_str() + 1, r) ||
            !ParseHex2(s.c_str() + 3, g) ||
            !ParseHex2(s.c_str() + 5, b)) return def;
    } else if (s.size() >= 4) {
        int a = HexVal(s[1]), c = HexVal(s[2]), d = HexVal(s[3]);
        if (a < 0 || c < 0 || d < 0) return def;
        r = (unsigned)a * 17; g = (unsigned)c * 17; b = (unsigned)d * 17;
    } else return def;
    return RGB(r, g, b);
}

/* cmd: 0=minimize 1=maximize/restore 2=close 3=restore 4=drag */
static void DoWindowCommand(int cmd) {
    HWND root = TbRoot();
    if (!root || !IsWindow(root)) return;
    if      (cmd == 0) ShowWindow(root, SW_MINIMIZE);
    else if (cmd == 1) ShowWindow(root, IsZoomed(root) ? SW_RESTORE : SW_MAXIMIZE);
    else if (cmd == 2) PostMessage(root, WM_CLOSE, 0, 0);
    else if (cmd == 3) ShowWindow(root, SW_RESTORE);
    else if (cmd == 4) {
        ReleaseCapture();
        SendMessage(root, WM_NCLBUTTONDOWN, HTCAPTION, 0);
    }
    if (g_tbWnd && IsWindow(g_tbWnd)) InvalidateRect(g_tbWnd, nullptr, FALSE);
}

static void PostWindowCommand(int cmd) {
    if (g_msgWnd) PostMessage(g_msgWnd, WM_APP_WINDOW_CMD, (WPARAM)cmd, 0);
    else DoWindowCommand(cmd);
}

/* 三个按钮从右到左依次为 close(2) / max(1) / min(0) */
static RECT TbButtonRect(int cmd, int W, int H) {
    int bw = TbScale(g_tbCfg.btnWidth);
    int x = W;
    for (int c = 2; c >= 0; --c) {
        bool show = (c == 0) ? g_tbCfg.showMin
                  : (c == 1) ? g_tbCfg.showMax : g_tbCfg.showClose;
        if (!show) continue;
        x -= bw;
        if (c == cmd) { RECT r = { x, 0, x + bw, H }; return r; }
    }
    RECT empty = { 0, 0, 0, 0 };
    return empty;
}
static int TbHit(int x, int y, int W, int H) {
    for (int c = 0; c < 3; ++c) {
        RECT r = TbButtonRect(c, W, H);
        if (r.right > r.left && x >= r.left && x < r.right && y >= 0 && y < H) return c;
    }
    return -1;
}
static int TbButtonsLeft(int W) {
    int left = W;
    for (int c = 0; c < 3; ++c) {
        RECT r = TbButtonRect(c, W, 1);
        if (r.right > r.left && r.left < left) left = r.left;
    }
    return left;
}

/* ---------------- v4.2 内置地址栏 ----------------
   标题栏中部放一个真正的 Edit 子控件（可输入、可复制、可聚焦），
   用 WM_CTLCOLOR 自绘配色 + SetWindowRgn 做圆角，回车直接导航。
   不显示地址栏时（默认）这里全部不生效，老界面完全不变。 */
static RECT TbAddressRect(int W, int H) {
    RECT empty = { 0, 0, 0, 0 };
    if (!g_tbCfg.showAddress) return empty;
    int gap = TbScale(8);
    int right = TbButtonsLeft(W) - gap;
    int minLeft = TbScale(120);                 /* 至少给图标 + 标题留这么宽 */
    int want = (g_tbCfg.addressWidth > 0)
             ? TbScale(g_tbCfg.addressWidth)
             : (right - minLeft - gap);         /* 0 = 占满剩余空间 */
    int left = right - want;
    if (left < minLeft) left = minLeft;
    int w = right - left;
    if (w < TbScale(80)) return empty;          /* 窗口太窄，暂时不显示 */
    int h = TbScale(g_tbCfg.addressHeight);
    if (h > H - TbScale(6)) h = H - TbScale(6);
    if (h < TbScale(16)) return empty;
    int top = (H - h) / 2;
    RECT r = { left, top, right, top + h };
    return r;
}

static HBRUSH AddressBrush() {
    if (g_addrBrush && g_addrBrushColor == g_tbCfg.addressBg) return g_addrBrush;
    if (g_addrBrush) { DeleteObject(g_addrBrush); g_addrBrush = nullptr; }
    g_addrBrushColor = g_tbCfg.addressBg;
    g_addrBrush = CreateSolidBrush(g_tbCfg.addressBg);
    return g_addrBrush;
}

static void SetAddressText(const std::wstring& t) {
    g_addrText = t;
    if (g_addrEdit && IsWindow(g_addrEdit)) SetWindowTextW(g_addrEdit, t.c_str());
}

/* 回车导航：本回调在 UI 线程，直接调 WebView2 */
static LRESULT CALLBACK AddrEditProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_KEYDOWN && w == VK_RETURN) {
        wchar_t buf[2048] = {};
        GetWindowTextW(h, buf, 2048);
        std::wstring url = buf;
        if (!url.empty()) {
            if (url.find(L"://") == std::wstring::npos &&
                url.find(L"about:") != 0 && url.find(L"data:")  != 0 &&
                url.find(L"file:")  != 0 && url.find(L"app://") != 0)
                url = L"https://" + url;
            if (g_webview) g_webview->Navigate(url.c_str());
        }
        return 0;
    }
    if (m == WM_NCDESTROY && g_oldAddrProc) {
        WNDPROC old = g_oldAddrProc;
        g_oldAddrProc = nullptr;
        SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)old);
        return CallWindowProc(old, h, m, w, l);
    }
    return CallWindowProc(g_oldAddrProc, h, m, w, l);
}

static void SyncAddressEdit(HWND tb) {
    if (!tb || !IsWindow(tb)) return;
    RECT rc = {};
    GetClientRect(tb, &rc);
    RECT ar = TbAddressRect(rc.right, rc.bottom);
    if (ar.right <= ar.left) {
        if (g_addrEdit) { DestroyWindow(g_addrEdit); g_addrEdit = nullptr; }
        return;
    }
    if (!g_addrEdit || !IsWindow(g_addrEdit)) {
        g_addrEdit = CreateWindowExW(0, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_LEFT,
            ar.left, ar.top, ar.right - ar.left, ar.bottom - ar.top,
            tb, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!g_addrEdit) return;
        g_oldAddrProc = (WNDPROC)GetWindowLongPtrW(g_addrEdit, GWLP_WNDPROC);
        SetWindowLongPtrW(g_addrEdit, GWLP_WNDPROC, (LONG_PTR)AddrEditProc);
        if (!g_addrText.empty()) SetWindowTextW(g_addrEdit, g_addrText.c_str());
    } else {
        MoveWindow(g_addrEdit, ar.left, ar.top,
                   ar.right - ar.left, ar.bottom - ar.top, TRUE);
    }
    if (g_addrFont) { DeleteObject(g_addrFont); g_addrFont = nullptr; }
    g_addrFont = CreateFontW(-TbScale(g_tbCfg.addressFontSize), 0, 0, 0, FW_NORMAL,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, g_tbCfg.font.c_str());
    SendMessage(g_addrEdit, WM_SETFONT, (WPARAM)g_addrFont, TRUE);
    SendMessage(g_addrEdit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
        (LPARAM)MAKELONG(TbScale(g_tbCfg.addressPadLeft), TbScale(6)));
    int r = TbScale(g_tbCfg.addressRadius);
    if (r > 0) {
        int w = ar.right - ar.left, h = ar.bottom - ar.top;
        if (r > h / 2) r = h / 2;
        HRGN rg = CreateRoundRectRgn(0, 0, w + 1, h + 1, r * 2, r * 2);
        if (rg) { if (SetWindowRgn(g_addrEdit, rg, TRUE) == 0) DeleteObject(rg); }
    } else {
        SetWindowRgn(g_addrEdit, nullptr, TRUE);
    }
    InvalidateRect(g_addrEdit, nullptr, FALSE);
}

static void DrawBtnGlyph(HDC dc, int cmd, int cx, int cy, COLORREF color, bool zoomed) {
    int penW = TbScale(1); if (penW < 1) penW = 1;
    HPEN pen = CreatePen(PS_SOLID, penW, color);
    HPEN oldPen = (HPEN)SelectObject(dc, pen);
    int s = TbScale(5), d = TbScale(3);
    if (cmd == 0) {                       /* 最小化：横线 */
        MoveToEx(dc, cx - s, cy, nullptr); LineTo(dc, cx + s, cy);
    } else if (cmd == 1) {                /* 最大化：方框；已最大化：两个叠框 */
        if (zoomed) {
            Rectangle(dc, cx - s + d, cy - s - d, cx + s + d - d, cy + s - d);
            Rectangle(dc, cx - s - d, cy - s + d, cx + s - d, cy + s + d);
        } else {
            Rectangle(dc, cx - s, cy - s, cx + s, cy + s);
        }
    } else {                              /* 关闭：X */
        MoveToEx(dc, cx - s, cy - s, nullptr); LineTo(dc, cx + s, cy + s);
        MoveToEx(dc, cx + s, cy - s, nullptr); LineTo(dc, cx - s, cy + s);
    }
    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

static void TbPaint(HWND h) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT rc; GetClientRect(h, &rc);
    int W = rc.right, H = rc.bottom;
    if (W <= 0 || H <= 0) { EndPaint(h, &ps); return; }

    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bm = CreateCompatibleBitmap(dc, W, H);
    HBITMAP oldBm = (HBITMAP)SelectObject(mem, bm);

    HBRUSH bg = CreateSolidBrush(g_tbCfg.bg);
    FillRect(mem, &rc, bg);
    DeleteObject(bg);

    /* 按钮 hover / 按下背景 */
    for (int c = 0; c < 3; ++c) {
        RECT r = TbButtonRect(c, W, H);
        if (r.right <= r.left) continue;
        if (c == g_tbHot || c == g_tbPressed) {
            COLORREF col = (c == 2) ? g_tbCfg.closeHover : g_tbCfg.hover;
            HBRUSH hb = CreateSolidBrush(col);
            FillRect(mem, &r, hb);
            DeleteObject(hb);
        }
    }

    /* 左侧图标 + 标题文字（v4.2：图标左边距可单独设置） */
    int pad = TbScale(g_tbCfg.padLeft);
    int iconPad = (g_tbCfg.iconPadLeft >= 0) ? TbScale(g_tbCfg.iconPadLeft) : pad;
    int isz = TbScale(g_tbCfg.iconSize);
    int textLeft = pad;
    if (g_tbIcon) {
        DrawIconEx(mem, iconPad, (H - isz) / 2, g_tbIcon, isz, isz, 0, nullptr, DI_NORMAL | DI_COMPAT);
        textLeft = iconPad + isz + TbScale(g_tbCfg.titlePadLeft);
    }
    HFONT font = CreateFontW(-TbScale(g_tbCfg.fontSize), 0, 0, 0, FW_NORMAL,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, g_tbCfg.font.c_str());
    HFONT oldFont = (HFONT)SelectObject(mem, font);
    SetBkMode(mem, TRANSPARENT);
    SetTextColor(mem, g_tbCfg.fg);
    RECT ar = TbAddressRect(W, H);
    int titleRight = (ar.right > ar.left) ? (ar.left - TbScale(8))
                                          : (TbButtonsLeft(W) - TbScale(8));
    RECT tr = { textLeft, 0, titleRight, H };
    if (tr.right < tr.left) tr.right = tr.left;
    DrawTextW(mem, g_tbTitle.c_str(), -1, &tr,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(mem, oldFont);
    DeleteObject(font);

    /* 按钮图标（空心矩形/线条，先切 NULL_BRUSH 防止白底方块） */
    HBRUSH nullBr = (HBRUSH)GetStockObject(NULL_BRUSH);
    HBRUSH oldBr = (HBRUSH)SelectObject(mem, nullBr);
    bool zoomed = IsZoomed(TbRoot()) ? true : false;
    for (int c = 0; c < 3; ++c) {
        RECT r = TbButtonRect(c, W, H);
        if (r.right <= r.left) continue;
        bool active = (c == g_tbHot || c == g_tbPressed);
        COLORREF col = (c == 2 && active) ? RGB(255, 255, 255) : g_tbCfg.fg;
        DrawBtnGlyph(mem, c, (r.left + r.right) / 2, (r.top + r.bottom) / 2, col, zoomed);
    }
    SelectObject(mem, oldBr);

    /* v4.2.2 底部分隔线：默认不画。需要时样式里设 showBottomBorder=1，
       颜色沿用 border，粗细由 bottomBorderHeight 控制（按 DPI 缩放）。 */
    if (g_tbCfg.showBottomBorder) {
        int bh = TbScale(g_tbCfg.bottomBorderHeight);
        if (bh < 1) bh = 1;
        if (bh > H) bh = H;
        RECT line = { 0, H - bh, W, H };
        HBRUSH lb = CreateSolidBrush(g_tbCfg.border);
        FillRect(mem, &line, lb);
        DeleteObject(lb);
    }

    BitBlt(dc, 0, 0, W, H, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBm);
    DeleteObject(bm);
    DeleteDC(mem);
    EndPaint(h, &ps);
}

static LRESULT CALLBACK TitleBarProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    int x = (int)(short)LOWORD(l), y = (int)(short)HIWORD(l);
    RECT rc; GetClientRect(h, &rc);
    switch (m) {
    case WM_PAINT:        TbPaint(h); return 0;
    case WM_ERASEBKGND:   return 1;                 /* 双缓冲，禁止擦除闪烁 */
    case WM_SIZE:         InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_LBUTTONDOWN: {
        int c = TbHit(x, y, rc.right, rc.bottom);
        g_tbPressed = c;
        if (c < 0) {
            /* 空白处按下 = 拖动整个窗口（系统接管模态移动循环） */
            ReleaseCapture();
            SendMessage(TbRoot(), WM_NCLBUTTONDOWN, HTCAPTION, 0);
        } else {
            SetCapture(h);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        int c = TbHit(x, y, rc.right, rc.bottom);
        if (g_tbPressed >= 0 && c == g_tbPressed) DoWindowCommand(c);
        g_tbPressed = -1;
        ReleaseCapture();
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONDBLCLK:
        if (TbHit(x, y, rc.right, rc.bottom) < 0) DoWindowCommand(1);
        return 0;
    case WM_MOUSEMOVE: {
        int c = TbHit(x, y, rc.right, rc.bottom);
        if (c != g_tbHot) { g_tbHot = c; InvalidateRect(h, nullptr, FALSE); }
        TRACKMOUSEEVENT tme = {};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = h;
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        g_tbHot = -1;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_SETCURSOR:
        SetCursor(LoadCursor(nullptr, IDC_ARROW));
        return TRUE;
    case WM_CTLCOLOREDIT:                 /* v4.2 地址栏配色 */
    case WM_CTLCOLORSTATIC: {
        HDC edc = (HDC)w;
        SetTextColor(edc, g_tbCfg.addressFg);
        SetBkColor(edc, g_tbCfg.addressBg);
        return (LRESULT)AddressBrush();
    }
    }
    return DefWindowProc(h, m, w, l);
}

/* v4.2.1 圆角缝隙填充：仅当用户显式指定 borderColor 时启用。
   把宿主（画板）/顶层窗口的客户区底色刷成指定色，圆角处即使留下 1px
   缝隙也不会露出易语言默认的白色画板背景。 */
static LRESULT HandleGapErase(HWND h, WPARAM w) {
    if (!g_borderColorSet) return -1;      /* 未启用，交给原窗口过程 */
    HDC dc = (HDC)w;
    RECT rc = {};
    GetClientRect(h, &rc);
    HBRUSH br = CreateSolidBrush(g_borderColor);
    if (br) { FillRect(dc, &rc, br); DeleteObject(br); }
    return 1;
}

/* v4.2.1：Win11 无边框窗口保留 WS_THICKFRAME 时，系统仍按标准窗口计算
   一圈不可见非客户区，客户区内缩、DWM 在外缘画 1px 浅色边框 —— 表现为
   窗口右侧与圆角处一条白边，标题栏按钮 hover 变红时对比最明显。
   这里把非客户区算成 0（直接返回 0、不调用原窗口过程，rgrc[0] 保持
   系统提议的窗口矩形），客户区铺满整个窗口；DWM 圆角/阴影由合成层保留。
   这是 Electron / WinUI 无边框窗口的标准做法。最大化时交回系统处理，
   避免窗口边缘超出屏幕盖住任务栏；Win10 RGN 回退路径不需要。 */
static bool HandleNcCalcSize(HWND h, WPARAM w) {
    return g_useDwmCorner && (w != 0) && !IsZoomed(h);
}

/* 宿主窗口尺寸/DPI 变化时自动重排：标题栏占顶部，WebView 占剩余区域 */
static void UpdateLayout(HWND host) {
    if (!host || !IsWindow(host)) return;
    RECT rc = {}; GetClientRect(host, &rc);
    int W = rc.right - rc.left, H = rc.bottom - rc.top;
    int h = TbScale(g_tbCfg.height);
    if (g_tbEnabled && g_tbWnd && IsWindow(g_tbWnd)) {
        MoveWindow(g_tbWnd, 0, 0, W, h, TRUE);
        ApplyTitleBarRegion(g_tbWnd);      /* v4.1.1：标题栏跟随窗口圆角 */
        SyncAddressEdit(g_tbWnd);          /* v4.2：地址栏随标题栏重排 */
    }
    if (g_controller) {
        RECT b;
        b.left = 0; b.top = g_tbEnabled ? h : 0;
        b.right = W; b.bottom = H;
        if (b.bottom < b.top) b.bottom = b.top;
        g_controller->put_Bounds(b);
    }
}

static LRESULT CALLBACK HostSubclassProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCALCSIZE && h == TbRoot() && HandleNcCalcSize(h, w)) return 0;
    if (m == WM_ERASEBKGND) {
        LRESULT g = HandleGapErase(h, w);
        if (g != -1) return g;
    }
    if (m == WM_SIZE || m == WM_DPICHANGED || m == WM_WINDOWPOSCHANGED) {
        if (m == WM_DPICHANGED) {
            g_tbDpi = (int)HIWORD(w);
            if (g_tbDpi <= 0) g_tbDpi = 96;
        }
        LRESULT r = CallWindowProc(g_oldHostProc, h, m, w, l);
        UpdateLayout(h);
        if (!g_useDwmCorner) ApplyWindowRadius();   /* v4.1.1：Win10 RGN 随尺寸重算 */
        return r;
    }
    if (m == WM_NCDESTROY) {
        WNDPROC old = g_oldHostProc;
        if (old) {
            SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)old);
            g_oldHostProc = nullptr;
        }
        return CallWindowProc(old ? old : DefWindowProcW, h, m, w, l);
    }
    return CallWindowProc(g_oldHostProc, h, m, w, l);
}

/* ---------------- v4.1.1 窗口圆角 ----------------
   Win11 (build >= 22000)：DWMWA_WINDOW_CORNER_PREFERENCE。由 DWM 在合成层
     裁剪整个窗口树（包含 WebView2 子窗口），带系统阴影、无锯齿，效果最好。
     v4.1 的 MakeBorderless 特意保留 WS_THICKFRAME，正是 DWM 圆角生效的前提。
   Win10 及以下：回退 SetWindowRgn(CreateRoundRectRgn)。父窗口区域会裁剪
     子窗口，所以 WebView2 四角同样不会露出方角；代价是硬边、无 DWM 阴影。
   最大化 / radius=0 时自动撤掉 RGN，避免屏幕四角被切掉。 */
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWCP_DONOTROUND
#define DWMWCP_DONOTROUND   1
#define DWMWCP_ROUND        2
#define DWMWCP_ROUNDSMALL   3
#endif

/* RtlGetNtVersionNumbers 不受 manifest 影响，比 GetVersionEx 可靠 */
static bool IsWin11OrLater() {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return false;
    typedef void (WINAPI *PFN_VER)(DWORD*, DWORD*, DWORD*);
    PFN_VER f = (PFN_VER)GetProcAddress(ntdll, "RtlGetNtVersionNumbers");
    if (!f) return false;
    DWORD major = 0, minor = 0, build = 0;
    f(&major, &minor, &build);
    build &= 0xFFFF;
    return (major > 10) || (major == 10 && build >= 22000);
}

/* 动态加载，避免新增 dwmapi.lib 链接依赖 */
static bool TryDwmCorner(HWND hwnd, int r) {
    HMODULE h = LoadLibraryW(L"dwmapi.dll");
    if (!h) return false;
    typedef HRESULT (WINAPI *PFN_DWM)(HWND, DWORD, LPCVOID, DWORD);
    PFN_DWM f = (PFN_DWM)GetProcAddress(h, "DwmSetWindowAttribute");
    if (!f) { FreeLibrary(h); return false; }
    int pref = (r <= 0) ? DWMWCP_DONOTROUND
             : (r <= 6) ? DWMWCP_ROUNDSMALL : DWMWCP_ROUND;
    HRESULT hr = f(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));
    FreeLibrary(h);
    return SUCCEEDED(hr);
}

/* v4.2.1：无边框窗口保留 WS_THICKFRAME 时 DWM 仍会画 1px 系统边框，
   浅色主题下是白色，圆角处表现为"一点白"。把它染成标题栏背景/自定义色。 */
#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif
static void TryDwmBorderColor(HWND hwnd, COLORREF cr) {
    HMODULE h = LoadLibraryW(L"dwmapi.dll");
    if (!h) return;
    typedef HRESULT (WINAPI *PFN_DWM)(HWND, DWORD, LPCVOID, DWORD);
    PFN_DWM f = (PFN_DWM)GetProcAddress(h, "DwmSetWindowAttribute");
    if (f) {
        COLORREF c = cr;
        f(hwnd, DWMWA_BORDER_COLOR, &c, sizeof(c));
    }
    FreeLibrary(h);
}

static void ApplyWindowRadius() {
    HWND root = TbRoot();
    if (!root || !IsWindow(root)) return;
    int r = (g_cornerRadius > 0) ? TbScale(g_cornerRadius) : 0;

    bool dwmOk = IsWin11OrLater() && TryDwmCorner(root, r);
    g_useDwmCorner = dwmOk;

    if (dwmOk) {
        /* v4.2.1：DWM 路径下同步设置边框色，消除 1px 白边 */
        TryDwmBorderColor(root, EffectiveBorderColor());
        SetWindowRgn(root, nullptr, TRUE);
        return;
    }
    if (r <= 0 || IsZoomed(root)) {
        SetWindowRgn(root, nullptr, TRUE);      /* 恢复默认矩形区域 */
        return;
    }
    RECT rc = {};
    GetWindowRect(root, &rc);
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;
    HRGN rg = CreateRoundRectRgn(0, 0, w + 1, h + 1, r * 2, r * 2);
    if (rg) {
        if (SetWindowRgn(root, rg, TRUE) == 0) DeleteObject(rg);
        /* 成功后 rg 归系统所有，禁止 DeleteObject */
    }
}

/* v4.2.1：Win11 走 DWM 合成层圆角，标题栏必须保持矩形。
   v4.2.0 在这里额外套了一层 GDI RGN 上圆角，半径取用户 radius（如 12），
   而 Win11 的 DWM 圆角是系统固定 ≈8px —— 两层半径不一致，多裁出的月牙
   露出画板白色背景，正是"圆角可以了但角上还有一点白"的根因。
   Win10 没有 DWM 圆角，顶层窗口用 SetWindowRgn 裁，标题栏仍需自己的
   上圆角 RGN（半径与顶层一致，不会露白）。 */
static void ApplyTitleBarRegion(HWND tb) {
    if (!tb || !IsWindow(tb)) return;
    if (g_useDwmCorner || g_cornerRadius <= 0) {
        SetWindowRgn(tb, nullptr, TRUE);   /* 清掉旧 RGN，恢复矩形 */
        return;
    }
    RECT rc = {};
    GetClientRect(tb, &rc);
    int W = rc.right, H = rc.bottom, r = TbScale(g_cornerRadius);
    if (W <= 0 || H <= 0 || r <= 0) return;
    if (r > H / 2) r = H / 2;
    HRGN a = CreateRoundRectRgn(0, 0, W + 1, H + 1, r * 2, r * 2);
    HRGN b = CreateRectRgn(0, r, W + 1, H + 1);
    HRGN c = CreateRectRgn(0, 0, 1, 1);
    if (a && b && c) {
        CombineRgn(c, a, b, RGN_OR);
        if (SetWindowRgn(tb, c, TRUE) == 0) DeleteObject(c);
    }
    if (a) DeleteObject(a);
    if (b) DeleteObject(b);
}

/* 顶层窗口子类：尺寸 / 最大化状态变化时重算 RGN（DWM 路径不需要） */
static LRESULT CALLBACK RootSubclassProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCCALCSIZE && HandleNcCalcSize(h, w)) return 0;
    if (m == WM_ERASEBKGND) {
        LRESULT g = HandleGapErase(h, w);
        if (g != -1) return g;
    }
    if (m == WM_SIZE || m == WM_WINDOWPOSCHANGED || m == WM_DPICHANGED) {
        LRESULT r = CallWindowProc(g_oldRootProc, h, m, w, l);
        if (!g_useDwmCorner) ApplyWindowRadius();
        return r;
    }
    if (m == WM_NCDESTROY) {
        WNDPROC old = g_oldRootProc;
        if (old) {
            SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)old);
            g_oldRootProc = nullptr;
        }
        return CallWindowProc(old ? old : DefWindowProcW, h, m, w, l);
    }
    return CallWindowProc(g_oldRootProc, h, m, w, l);
}

static void EnsureRootHook(HWND host, HWND root) {
    if (!root || !IsWindow(root) || g_oldRootProc) return;
    if (root == host && g_oldHostProc) return;  /* HostSubclassProc 已接管 WM_SIZE */
    g_oldRootProc = (WNDPROC)GetWindowLongPtrW(root, GWLP_WNDPROC);
    SetWindowLongPtrW(root, GWLP_WNDPROC, (LONG_PTR)RootSubclassProc);
}

/* 去掉系统标题栏（保留 WS_THICKFRAME，窗口边缘仍可拉伸） */
static void MakeBorderless(HWND h) {
    LONG_PTR s = GetWindowLongPtrW(h, GWL_STYLE);
    s &= ~(WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX);
    SetWindowLongPtrW(h, GWL_STYLE, s);
    SetWindowPos(h, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
}

static bool CreateTitleBar(HWND host) {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TitleBarProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = TB_CLASS;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;

    RECT rc = {}; GetClientRect(host, &rc);
    int h = TbScale(g_tbCfg.height);
    g_tbWnd = CreateWindowExW(0, TB_CLASS, L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
        0, 0, rc.right, h, host, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_tbWnd) return false;

    if (g_oldHostProc == nullptr) {
        g_oldHostProc = (WNDPROC)GetWindowLongPtrW(host, GWLP_WNDPROC);
        SetWindowLongPtrW(host, GWLP_WNDPROC, (LONG_PTR)HostSubclassProc);
    }
    UpdateLayout(host);
    return true;
}

/* ---------------- 隐藏消息窗口：保证 UI 线程执行 ---------------- */
static LRESULT CALLBACK MsgWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_APP_WINDOW_CMD) {
        DoWindowCommand((int)w);       /* 窗口命令统一在 UI 线程执行 */
        return 0;
    }
    if (m == WM_APP_APPLY_RADIUS) {
        ApplyWindowRadius();           /* 运行时改圆角，统一在 UI 线程执行 */
        ApplyTitleBarRegion(g_tbWnd);
        return 0;
    }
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
            } else if (c.kind == UI_APPLY_COOKIES) {
                ApplyCookiesToWebView();       /* v4.3：运行时增删 Cookie，UI 线程执行 */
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

/* v4.2：页面地址变化时自动同步到内置地址栏（含网页内部 location 跳转） */
class SourceChangedHandler : public ICoreWebView2SourceChangedEventHandler {
    LONG ref_;
public:
    SourceChangedHandler() : ref_(1) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2SourceChangedEventHandler) {
            *ppv = static_cast<ICoreWebView2SourceChangedEventHandler*>(this);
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
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender,
                                     ICoreWebView2SourceChangedEventArgs*) override {
        if (sender && g_addrEdit && IsWindow(g_addrEdit)) {
            LPWSTR uri = nullptr;
            if (SUCCEEDED(sender->get_Source(&uri)) && uri) {
                if (g_addrText.empty()) SetWindowTextW(g_addrEdit, uri);
                CoTaskMemFree(uri);
            }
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

/* ============================================================
 * v4.3：CDP 局域网网关 / 浏览器指纹 / 启动前 Cookie
 * ============================================================ */

static std::string ReplaceAllStr(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    size_t p = 0;
    while ((p = s.find(from, p)) != std::string::npos) {
        s.replace(p, from.size(), to);
        p += to.size();
    }
    return s;
}
static std::string LowerCopy(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
    return s;
}
/* 把 UTF-8 文本转成安全的 JS 字符串字面量（不含外层调用，返回带引号） */
static std::string JsQuote(const std::string& s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"':  out += "\\\""; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:
            if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", (unsigned)c); out += b; }
            else out += (char)c;
        }
    }
    out += '"';
    return out;
}
static void FpDef(std::string& s, const char* obj, const char* prop, const std::string& val) {
    s += "try{Object.defineProperty("; s += obj; s += ','; s += JsQuote(prop);
    s += ",{get:function(){return "; s += val; s += ";},configurable:true,enumerable:true});}catch(e){}";
}
static std::string JsArrayFrom(const std::string& v) {
    if (v.empty()) return "";
    if (v[0] == '[') return v;              /* 直接给 JS 数组字面量 */
    std::string out = "[";
    size_t i = 0;
    while (i < v.size()) {
        size_t j = v.find(',', i);
        if (j == std::string::npos) j = v.size();
        std::string item = v.substr(i, j - i);
        if (!item.empty()) { if (out.size() > 1) out += ','; out += JsQuote(item); }
        i = j + 1;
    }
    out += ']';
    return out;
}

/* 根据指纹 JSON 生成「文档创建前」注入脚本。
   所有字段都可选；customScript 可追加任意 JS（高级扩展）。 */
static std::wstring BuildFingerprintScript(const std::string& j) {
    std::string s = "(function(){'use strict';";
    std::string v;
    std::string ua = JsonGetString(j, "userAgent");
    if (!ua.empty()) {
        FpDef(s, "navigator", "userAgent", JsQuote(ua));
        std::string av = ua;
        size_t p = av.find("Mozilla/");
        if (p == 0) av = av.substr(8);
        FpDef(s, "navigator", "appVersion", JsQuote(av));
    }
    v = JsonGetString(j, "platform");
    if (!v.empty()) FpDef(s, "navigator", "platform", JsQuote(v));
    v = JsonGetString(j, "vendor");
    if (!v.empty()) FpDef(s, "navigator", "vendor", JsQuote(v));
    v = JsonGetString(j, "vendorSub");
    if (!v.empty()) FpDef(s, "navigator", "vendorSub", JsQuote(v));
    v = JsonGetString(j, "productSub");
    if (!v.empty()) FpDef(s, "navigator", "productSub", JsQuote(v));
    v = JsonGetString(j, "language");
    if (!v.empty()) FpDef(s, "navigator", "language", JsQuote(v));
    v = JsonGetString(j, "languages");
    if (!v.empty()) FpDef(s, "navigator", "languages", JsArrayFrom(v));
    v = JsonGetString(j, "plugins");
    if (FindKey(j, "plugins") != std::string::npos) FpDef(s, "navigator", "plugins", JsArrayFrom(v));
    v = JsonGetString(j, "doNotTrack");
    if (!v.empty()) FpDef(s, "navigator", "doNotTrack", JsQuote(v));

    if (FindKey(j, "hardwareConcurrency") != std::string::npos)
        FpDef(s, "navigator", "hardwareConcurrency", std::to_string(JsonGetInt(j, "hardwareConcurrency")));
    if (FindKey(j, "deviceMemory") != std::string::npos)
        FpDef(s, "navigator", "deviceMemory", std::to_string(JsonGetInt(j, "deviceMemory")));
    if (FindKey(j, "maxTouchPoints") != std::string::npos)
        FpDef(s, "navigator", "maxTouchPoints", std::to_string(JsonGetInt(j, "maxTouchPoints")));
    /* 自动化标志：默认抹成 false，除非显式传 1 */
    FpDef(s, "navigator", "webdriver", JsonGetBool(j, "webdriver", 0) ? "true" : "false");

    if (FindKey(j, "screenWidth") != std::string::npos)
        FpDef(s, "screen", "width", std::to_string(JsonGetInt(j, "screenWidth")));
    if (FindKey(j, "screenHeight") != std::string::npos)
        FpDef(s, "screen", "height", std::to_string(JsonGetInt(j, "screenHeight")));
    if (FindKey(j, "availWidth") != std::string::npos)
        FpDef(s, "screen", "availWidth", std::to_string(JsonGetInt(j, "availWidth")));
    if (FindKey(j, "availHeight") != std::string::npos)
        FpDef(s, "screen", "availHeight", std::to_string(JsonGetInt(j, "availHeight")));
    if (FindKey(j, "colorDepth") != std::string::npos)
        FpDef(s, "screen", "colorDepth", std::to_string(JsonGetInt(j, "colorDepth")));
    if (FindKey(j, "pixelDepth") != std::string::npos)
        FpDef(s, "screen", "pixelDepth", std::to_string(JsonGetInt(j, "pixelDepth")));
    if (FindKey(j, "devicePixelRatio") != std::string::npos)
        FpDef(s, "window", "devicePixelRatio", std::to_string(JsonGetInt(j, "devicePixelRatio")));

    std::string tz = JsonGetString(j, "timezone");
    if (!tz.empty()) {
        s += "try{var _ro=Intl.DateTimeFormat.prototype.resolvedOptions;";
        s += "Intl.DateTimeFormat.prototype.resolvedOptions=function(){var r=_ro.apply(this,arguments);";
        s += "try{Object.defineProperty(r,'timeZone',{value:"; s += JsQuote(tz);
        s += ",configurable:true,enumerable:true});}catch(e){r.timeZone="; s += JsQuote(tz);
        s += ";}return r;};}catch(e){}";
    }
    if (FindKey(j, "timezoneOffset") != std::string::npos) {
        s += "try{Date.prototype.getTimezoneOffset=function(){return ";
        s += std::to_string(JsonGetInt(j, "timezoneOffset")); s += ";};}catch(e){}";
    }

    std::string wv = JsonGetString(j, "webglVendor");
    std::string wr = JsonGetString(j, "webglRenderer");
    if (!wv.empty() || !wr.empty()) {
        s += "try{[typeof WebGLRenderingContext!=='undefined'?WebGLRenderingContext:null,";
        s += "typeof WebGL2RenderingContext!=='undefined'?WebGL2RenderingContext:null].forEach(function(C){";
        s += "if(!C)return;var _g=C.prototype.getParameter;C.prototype.getParameter=function(x){";
        if (!wv.empty()) { s += "if(x===37445)return "; s += JsQuote(wv); s += ";"; }
        if (!wr.empty()) { s += "if(x===37446)return "; s += JsQuote(wr); s += ";"; }
        s += "return _g.apply(this,arguments);};});}catch(e){}";
    }

    std::string custom = JsonGetString(j, "customScript");
    if (!custom.empty()) { s += "try{"; s += custom; s += "}catch(e){}"; }
    s += "})();";
    return Utf8ToWide(s);
}

class AddScriptCompletedHandler : public ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler {
    LONG ref_;
public:
    AddScriptCompletedHandler() : ref_(1) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler) {
            *ppv = static_cast<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler*>(this);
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
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT, LPCWSTR) override { return S_OK; }
};

static void ApplyFingerprintToWebView() {
    if (!g_webview) return;
    std::wstring script;
    { std::lock_guard<std::mutex> lock(g_fpMutex); script = g_fpScript; }
    if (script.empty()) return;
    AddScriptCompletedHandler* h = new AddScriptCompletedHandler();
    g_webview->AddScriptToExecuteOnDocumentCreated(script.c_str(), h);
    h->Release();
}

/* ---------------- v4.3.2：Cookie 域名兜底 + 写入诊断 ----------------
   微软文档：AddOrUpdateCookie 「will fail if the domain of the given cookie
   is not specified」；且 ".bing.com" / "bing.com" / "www.bing.com"
   被视为三个不同的域。SW_AddCookie 的字符串格式天然没有域名信息，
   所以这里在真正写入前，用起始 URL 的主机名兜底。 */
static void CookieDiag(const char* msg) {
    if (g_diagDir.empty()) return;
    std::wstring p = g_diagDir + L"\\sw_cookie_log.txt";
    FILE* f = _wfopen(p.c_str(), L"a");
    if (f) { fprintf(f, "%s\n", msg); fclose(f); }
}
/* 只记 name 不记 value，避免明文 Cookie 落盘 */
static void CookieDiagName(const char* tag, const std::wstring& name) {
    char n[256] = {};
    WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, n, sizeof(n) - 1, nullptr, nullptr);
    char buf[320];
    snprintf(buf, sizeof(buf), "%s name=%s", tag, n);
    CookieDiag(buf);
}
static std::wstring GuessCookieDomain() {
    std::wstring u = g_startUrl;
    size_t p = u.find(L"://");
    if (p == std::wstring::npos) return L"";
    p += 3;
    size_t e = u.find_first_of(L"/?#", p);
    std::wstring host = u.substr(p, e == std::wstring::npos ? std::wstring::npos : e - p);
    size_t at = host.rfind(L'@');
    if (at != std::wstring::npos) host = host.substr(at + 1);
    size_t colon = host.find(L':');
    if (colon != std::wstring::npos) host = host.substr(0, colon);
    if (host.empty()) return L"";
    /* www.amazon.com -> .amazon.com（domain cookie，www 及其它子域都能收到） */
    if (host.size() > 4 && host.compare(0, 4, L"www.") == 0)
        return L"." + host.substr(4);
    return host;
}

/* 在 Navigate 之前把预设 Cookie 写进 CookieManager（同步调用，UI 线程） */
static void ApplyCookiesToWebView() {
    if (!g_webview) return;
    ICoreWebView2_2* wv2 = nullptr;
    if (FAILED(g_webview->QueryInterface(IID_ICoreWebView2_2, (void**)&wv2)) || !wv2) return;
    ICoreWebView2CookieManager* mgr = nullptr;
    if (SUCCEEDED(wv2->get_CookieManager(&mgr)) && mgr) {
        if (g_cookieClear.exchange(0)) mgr->DeleteAllCookies();
        std::vector<CookieDelete> dels;
        std::vector<CookieSpec>   adds;
        {
            std::lock_guard<std::mutex> lock(g_cookieMutex);
            dels = g_cookieDeletes;
            g_cookieDeletes.clear();      /* 删除是一次性动作，不能每次重放 */
            adds = g_cookies;             /* 添加可幂等重放（AddOrUpdate） */
        }
        for (const auto& d : dels)
            mgr->DeleteCookiesWithDomainAndPath(d.name.c_str(), d.domain.c_str(), d.path.c_str());
        const std::wstring autoDomain = GuessCookieDomain();
        int okCnt = 0, failCreate = 0, failAdd = 0, noDomain = 0;
        for (const CookieSpec& c0 : adds) {
            CookieSpec c = c0;
            if (c.domain.empty()) c.domain = autoDomain;   /* v4.3.2 自动兜底 */
            if (c.domain.empty()) { ++noDomain; CookieDiagName("noDomain", c.name); continue; }
            ICoreWebView2Cookie* ck = nullptr;
            HRESULT hr = mgr->CreateCookie(c.name.c_str(), c.value.c_str(),
                    c.domain.c_str(), c.path.c_str(), &ck);
            if (FAILED(hr) || !ck) {
                ++failCreate;
                if (ck) ck->Release();
                CookieDiagName("createFail", c.name);
                continue;
            }
            if (c.expires >= 0) ck->put_Expires(c.expires);
            ck->put_IsHttpOnly(c.httpOnly);
            ck->put_IsSecure(c.secure);
            if (c.sameSite >= 0 && c.sameSite <= 2)
                ck->put_SameSite((COREWEBVIEW2_COOKIE_SAME_SITE_KIND)c.sameSite);
            if (FAILED(mgr->AddOrUpdateCookie(ck))) {
                ++failAdd;
                CookieDiagName("addFail", c.name);
            } else ++okCnt;
            ck->Release();
        }
        char buf[256];
        snprintf(buf, sizeof(buf),
            "apply: total=%d ok=%d createFail=%d addFail=%d noDomain=%d autoDomain=%s",
            (int)adds.size(), okCnt, failCreate, failAdd, noDomain,
            autoDomain.empty() ? "<none>" : "<from startUrl>");
        CookieDiag(buf);
        mgr->Release();
    }
    wv2->Release();
}

/* ---------------- CDP 局域网网关 ---------------- */
static void CdpDiag(const char* msg) {
    if (g_gatewayDiag.empty()) return;
    std::wstring p = g_gatewayDiag + L"\\sw_cdp_gateway.txt";
    FILE* f = _wfopen(p.c_str(), L"a");
    if (f) { fprintf(f, "%s\n", msg); fclose(f); }
}
static bool SendAll(SOCKET s, const char* p, int n) {
    while (n > 0) {
        int k = send(s, p, n, 0);
        if (k <= 0) return false;
        p += k; n -= k;
    }
    return true;
}
static SOCKET ConnectUpstream(int port) {
    /* 浏览器进程可能刚起来，CDP 服务尚未监听：最多重试 3 秒 */
    for (int i = 0; i < 30; ++i) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return INVALID_SOCKET;
        sockaddr_in a = {};
        a.sin_family = AF_INET;
        a.sin_port = htons((u_short)port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(s, (sockaddr*)&a, sizeof(a)) == 0) return s;
        closesocket(s);
        Sleep(100);
    }
    return INVALID_SOCKET;
}
static std::string GetHeaderVal(const std::string& head, const char* key) {
    std::string low = LowerCopy(head);
    std::string k = LowerCopy(std::string(key)) + ":";
    size_t p = low.find("\r\n" + k);
    if (p == std::string::npos) {
        if (low.rfind(k, 0) == 0) p = 0; else return "";
    } else p += 2;
    size_t b = p + k.size();
    while (b < head.size() && head[b] == ' ') ++b;
    size_t e = head.find("\r\n", b);
    if (e == std::string::npos) e = head.size();
    return head.substr(b, e - b);
}
static std::string ReplaceHostHeader(const std::string& head, const std::string& newHost) {
    std::string out;
    size_t i = 0;
    while (i < head.size()) {
        size_t e = head.find("\r\n", i);
        if (e == std::string::npos) { out += head.substr(i); break; }
        std::string line = head.substr(i, e - i);
        if (LowerCopy(line).rfind("host:", 0) == 0) line = "Host: " + newHost;
        out += line + "\r\n";
        i = e + 2;
    }
    return out;
}
static std::string FixContentLength(const std::string& headers, size_t n) {
    std::string out;
    size_t i = 0;
    while (i < headers.size()) {
        size_t e = headers.find("\r\n", i);
        if (e == std::string::npos) { out += headers.substr(i); break; }
        std::string line = headers.substr(i, e - i);
        if (LowerCopy(line).rfind("content-length:", 0) == 0)
            line = "Content-Length: " + std::to_string(n);
        out += line + "\r\n";
        i = e + 2;
    }
    return out;
}
static void RelayBoth(SOCKET a, SOCKET b) {
    char buf[8192];
    for (;;) {
        fd_set rd; FD_ZERO(&rd); FD_SET(a, &rd); FD_SET(b, &rd);
        timeval tv; tv.tv_sec = 300; tv.tv_usec = 0;
        if (select(0, &rd, nullptr, nullptr, &tv) <= 0) break;
        if (FD_ISSET(a, &rd)) {
            int n = recv(a, buf, sizeof(buf), 0);
            if (n <= 0 || !SendAll(b, buf, n)) break;
        }
        if (FD_ISSET(b, &rd)) {
            int n = recv(b, buf, sizeof(buf), 0);
            if (n <= 0 || !SendAll(a, buf, n)) break;
        }
    }
}
static size_t HeaderContentLength(const std::string& headers) {
    std::string v = GetHeaderVal(headers, "Content-Length");
    if (v.empty()) return (size_t)-1;
    return (size_t)strtoul(v.c_str(), nullptr, 10);
}
static void HandleHttp(SOCKET cli, SOCKET up, const std::string& head,
                       const std::string& clientHost, int cdpPort) {
    std::string upHost = "127.0.0.1:" + std::to_string(cdpPort);
    std::string req = ReplaceHostHeader(head, upHost);
    if (!SendAll(up, req.data(), (int)req.size())) return;
    std::string resp;
    char buf[8192];
    size_t hp = std::string::npos;
    while (resp.size() < 262144) {
        int n = recv(up, buf, sizeof(buf), 0);
        if (n <= 0) break;
        resp.append(buf, n);
        hp = resp.find("\r\n\r\n");
        if (hp != std::string::npos) break;
    }
    if (hp == std::string::npos) return;
    std::string headers = resp.substr(0, hp + 4);
    std::string body = resp.substr(hp + 4);
    size_t need = HeaderContentLength(headers);
    if (need != (size_t)-1) {
        while (body.size() < need && body.size() < 8388608) {
            int n = recv(up, buf, sizeof(buf), 0);
            if (n <= 0) break;
            body.append(buf, n);
        }
    }
    /* 关键：把 /json/version 与 /json/list 里指向 127.0.0.1 的 ws:// 地址
       改写成客户端实际访问的局域网地址，DevTools 才能从另一台机器连上。 */
    body = ReplaceAllStr(body, "127.0.0.1:" + std::to_string(cdpPort), clientHost);
    body = ReplaceAllStr(body, "localhost:" + std::to_string(cdpPort), clientHost);
    headers = FixContentLength(headers, body.size());
    std::string out = headers + body;
    SendAll(cli, out.data(), (int)out.size());
}
static void HandleClient(SOCKET cli, int cdpPort, int lanPort) {
    int ms = 15000;
    setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, (char*)&ms, sizeof(ms));
    std::string head;
    char buf[4096];
    while (head.size() < 65536) {
        int n = recv(cli, buf, sizeof(buf), 0);
        if (n <= 0) { closesocket(cli); return; }
        head.append(buf, n);
        if (head.find("\r\n\r\n") != std::string::npos) break;
    }
    std::string host = GetHeaderVal(head, "Host");
    if (host.empty()) host = "127.0.0.1:" + std::to_string(lanPort);
    if (host.find(':') == std::string::npos) host += ":" + std::to_string(lanPort);
    bool ws = LowerCopy(head).find("upgrade: websocket") != std::string::npos;
    SOCKET up = ConnectUpstream(cdpPort);
    if (up == INVALID_SOCKET) {
        const char* e = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        SendAll(cli, e, (int)strlen(e));
        closesocket(cli);
        return;
    }
    setsockopt(up, SOL_SOCKET, SO_RCVTIMEO, (char*)&ms, sizeof(ms));
    if (ws) {
        std::string req = ReplaceHostHeader(head, "127.0.0.1:" + std::to_string(cdpPort));
        if (SendAll(up, req.data(), (int)req.size())) RelayBoth(cli, up);
    } else {
        HandleHttp(cli, up, head, host, cdpPort);
    }
    closesocket(up);
    closesocket(cli);
}
static void CdpGatewayMain(int lanPort, int cdpPort) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { CdpDiag("WSAStartup failed"); return; }
    SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv == INVALID_SOCKET) { CdpDiag("socket failed"); return; }
    int on = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (char*)&on, sizeof(on));
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)lanPort);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(srv, (sockaddr*)&a, sizeof(a)) != 0) {
        CdpDiag("bind failed (port occupied?)"); closesocket(srv); return;
    }
    if (listen(srv, 32) != 0) { CdpDiag("listen failed"); closesocket(srv); return; }
    {
        std::lock_guard<std::mutex> lock(g_gatewayMutex);
        g_gatewaySock = srv;
    }
    char msg[160];
    snprintf(msg, sizeof(msg), "gateway listening 0.0.0.0:%d -> 127.0.0.1:%d", lanPort, cdpPort);
    CdpDiag(msg);
    while (!g_gatewayStop.load()) {
        fd_set rd; FD_ZERO(&rd); FD_SET(srv, &rd);
        timeval tv; tv.tv_sec = 0; tv.tv_usec = 200000;
        if (select(0, &rd, nullptr, nullptr, &tv) <= 0) continue;
        SOCKET cli = accept(srv, nullptr, nullptr);
        if (cli == INVALID_SOCKET) continue;
        std::thread(HandleClient, cli, cdpPort, lanPort).detach();
    }
    {
        std::lock_guard<std::mutex> lock(g_gatewayMutex);
        g_gatewaySock = INVALID_SOCKET;
    }
    closesocket(srv);
    CdpDiag("gateway stopped");
    /* 故意不调用 WSACleanup：可能还有 detached 连接线程在用 Winsock */
}
/* v4.3.3：确认上游 DevTools 真的在 127.0.0.1:cdpPort 上应答 /json/version。
   仅用于诊断留痕，不阻断网关（浏览器刚起来时可能尚未就绪）。 */
static bool VerifyCdpUpstream(int cdpPort) {
    SOCKET s = ConnectUpstream(cdpPort);
    if (s == INVALID_SOCKET) return false;
    const char* req = "GET /json/version HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    bool ok = false;
    if (SendAll(s, req, (int)strlen(req))) {
        char buf[2048];
        int ms = 2000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char*)&ms, sizeof(ms));
        int n = recv(s, buf, sizeof(buf) - 1, 0);
        if (n > 0) {
            buf[n] = 0;
            ok = strstr(buf, "200") != nullptr && strstr(buf, "Browser") != nullptr;
        }
    }
    closesocket(s);
    return ok;
}

static void StartCdpGateway() {
    if (g_devMode.load() == 0) return;        /* 发布态一律不开局域网后门 */
    int lan = g_lanPort.load(), cdp = g_cdpPort.load();
    if (lan <= 0 || cdp <= 0) return;
    g_gatewayDiag = g_diagDir;                /* CdpDiag 依赖它，必须先设 */
    if (lan == cdp) {
        CdpDiag("ERROR lanPort == cdpPort, refuse to start (would self-loop)");
        return;
    }
    /* 一一对应关系落盘，排查时可直接看每个实例的真实上游端口 */
    {
        char m[200];
        snprintf(m, sizeof(m),
                 "instance mapping 0.0.0.0:%d -> 127.0.0.1:%d pid=%lu",
                 lan, cdp, (unsigned long)GetCurrentProcessId());
        CdpDiag(m);
    }
    CdpDiag(VerifyCdpUpstream(cdp) ? "upstream /json/version OK"
                                   : "WARN upstream /json/version not ready yet");
    std::lock_guard<std::mutex> lock(g_gatewayMutex);
    if (g_gatewayThread) return;
    g_gatewayStop = false;
    g_gatewayThread = new std::thread(CdpGatewayMain, lan, cdp);
}
static void StopCdpGateway() {
    SOCKET s;
    std::thread* t = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_gatewayMutex);
        g_gatewayStop = true;
        s = g_gatewaySock;
        t = g_gatewayThread;
    }
    /* 只 shutdown 唤醒 select，不在这里 closesocket：
       监听 socket 由网关线程自己关闭，避免重复关闭已被复用的句柄。 */
    if (s != INVALID_SOCKET) shutdown(s, SD_BOTH);
    /* join 必须在锁外：网关线程退出前也要拿 g_gatewayMutex */
    if (t) {
        if (t->joinable()) t->join();
        {
            std::lock_guard<std::mutex> lock(g_gatewayMutex);
            if (g_gatewayThread == t) g_gatewayThread = nullptr;
        }
        delete t;
    }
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
            /* v4.2：地址栏自动显示当前 URL（页面内跳转也会触发） */
            SourceChangedHandler* sh = new SourceChangedHandler();
            g_webview->add_SourceChanged(sh, &g_srcToken);
            sh->Release();
            /* v4.1：启用内置标题栏时，Bounds 自动从标题栏下方开始 */
            UpdateLayout(g_hostWnd);
            /* WebView2 的子窗口是异步创建的，可能压在标题栏上面，这里提到最顶层 */
            if (g_tbEnabled && g_tbWnd && IsWindow(g_tbWnd))
                SetWindowPos(g_tbWnd, HWND_TOP, 0, 0, 0, 0,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            ApplyConfigToWebView();
            /* v4.3：指纹脚本必须在任何文档创建之前注册；
               预设 Cookie 必须在 Navigate 之前写入（首页请求即可带上）。 */
            ApplyFingerprintToWebView();
            ApplyCookiesToWebView();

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
            /* v4.3：浏览器进程此时必然已启动，CDP 内部端口可用，开局域网网关 */
            StartCdpGateway();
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

    /* 无论是否启用内置标题栏，都先找出真正的顶层窗口：
       易语言常把"画板"句柄传给 SW_Init，窗口命令（最小化/关闭/拖拽）
       必须打在顶层窗口上才有效。 */
    g_rootWnd = GetAncestor(hostWnd, GA_ROOT);
    if (!g_rootWnd) g_rootWnd = hostWnd;

    /* v4.1 内置标题栏：在创建 WebView2 环境之前把宿主窗口改为无边框并建好
       标题栏子窗口，Controller 完成时 UpdateLayout 才知道要下移多少。 */
    if (g_tbEnabled) {
        HWND root = TbRoot();
        g_tbDpi = GetWindowDpiSafe(root);
        if (g_tbTitle.empty()) {
            wchar_t buf[512] = {};
            GetWindowTextW(root, buf, 512);
            g_tbTitle = buf;
        }
        if (!g_tbIcon) {
            HICON h = (HICON)SendMessage(root, WM_GETICON, ICON_SMALL, 0);
            if (h) g_tbIcon = CopyIcon(h);   /* 复制一份，避免宿主释放后成野图标 */
        }
        MakeBorderless(root);
        CreateTitleBar(hostWnd);   /* 标题栏与 WebView 同为画板子窗口，坐标系一致 */
    }

    /* v4.1.1 窗口圆角：无论是否启用内置标题栏都可用。
       先挂顶层窗口子类（拉伸 / 最大化时重算 RGN），再应用一次。 */
    if (g_cornerRadius > 0) {
        EnsureRootHook(hostWnd, g_rootWnd);
        ApplyWindowRadius();
        ApplyTitleBarRegion(g_tbWnd);
    }

    /* v4.3.3：创建环境前最后一道隔离检查。SW_SetRemoteDebug 可能调用得很早，
       期间别的终端也许抢先占用了推导出的内部端口。这里再次探测，必要时
       改写启动参数，保证 --remote-debugging-port 与网关转发目标一致且唯一。 */
    if (g_devMode.load() != 0 && g_cdpPort.load() > 0) {
        int old = g_cdpPort.load();
        int p = PickFreeCdpPort(old, g_lanPort.load());
        if (p != old) {
            g_cdpPort = p;
            SetDebugArgs(p);
        }
    }

    /* v4.3.3：UserDataFolder 独占性检查。共用同一个 UDF 时 WebView2 会复用
       同一个 msedgewebview2.exe 浏览器进程（以及同一个调试端口），多终端
       会全部挤进第一个实例。这里只做诊断告警，不擅自改宿主传进来的路径。 */
    if (!udf.empty()) {
        std::wstring oldp = udf + L"\\sw_instance.txt";
        FILE* f0 = _wfopen(oldp.c_str(), L"r");
        if (f0) {
            wchar_t line[1024] = {};
            if (fgetws(line, 1024, f0)) {
                unsigned long oldPid = 0;
                if (swscanf(line, L"PID=%lu", &oldPid) == 1 && oldPid != 0 &&
                    oldPid != (unsigned long)GetCurrentProcessId()) {
                    HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, (DWORD)oldPid);
                    if (h) {
                        DWORD code = 0;
                        BOOL got = GetExitCodeProcess(h, &code);
                        CloseHandle(h);
                        if (got && code == STILL_ACTIVE) {
                            std::wstring warn = udf + L"\\sw_instance_warn.txt";
                            FILE* fw = _wfopen(warn.c_str(), L"w");
                            if (fw) {
                                fwprintf(fw,
                                         L"WARN UserDataFolder shared with live instance PID=%lu\n",
                                         oldPid);
                                fclose(fw);
                            }
                        }
                    }
                }
            }
            fclose(f0);
        }
    }

    /* v4.3.3 实例诊断：把 PID / UserDataFolder / 对外端口 / 内部端口落盘，
       调度侧可直接核对「对外端口 -> 实例」的一一对应关系。 */
    if (!udf.empty()) {
        std::wstring diag = udf + L"\\sw_instance.txt";
        FILE* f = _wfopen(diag.c_str(), L"w");
        if (f) {
            fwprintf(f, L"PID=%lu UDF=%s LAN=%d CDP=%d DEV=%d\n",
                     (unsigned long)GetCurrentProcessId(), udf.c_str(),
                     g_lanPort.load(), g_cdpPort.load(), g_devMode.load());
            fclose(f);
        }
    }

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
    /* 启用内置标题栏时，易语言仍按"整个客户区"传 (0,0,宽,高) 即可，
       DLL 自动把上边界下移一个标题栏高度，旧代码不用改。 */
    if (g_tbEnabled) c.rc.top += TbScale(g_tbCfg.height);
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
    if (port <= 0 || port > 65535) { g_cdpPort = 0; return; }
    if (g_devMode.load() == 0) return;   /* 发布态：拒绝开启调试端口 */
    g_cdpPort = port;
    SetDebugArgs(port);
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

/* ============================================================
 * v4.3 新增导出
 * ============================================================ */

/* 开启 CDP 局域网网关：监听 0.0.0.0:lanPort，转发到本实例独立的
   127.0.0.1:cdpPort。发布态（SW_SetDevMode(0)）下直接忽略；传 0 关闭。
   必须在 SW_Init 之前调用。
   v4.3.3：若宿主未调 SW_SetDebugPort，内部端口由 lanPort 唯一推导
   （绝不再写死 9233），并在设置前用 bind 探测是否被别的实例占用，
   冲突则顺延到空闲端口；保证每个对外端口一一对应自己的 DevTools。 */
BRIDGE_API void BRIDGE_CALL SW_SetRemoteDebug(int lanPort) {
    if (lanPort <= 0 || lanPort > 65535) { g_lanPort = 0; return; }
    if (g_devMode.load() == 0) return;   /* 发布态：拒绝开局域网后门 */
    int cdp = g_cdpPort.load();
    if (cdp <= 0) cdp = DeriveCdpPort(lanPort);
    if (cdp == lanPort) cdp = (lanPort == 65535) ? (lanPort - 1) : (lanPort + 1);
    cdp = PickFreeCdpPort(cdp, lanPort);
    g_cdpPort = cdp;
    SetDebugArgs(cdp);
    g_lanPort = lanPort;
}

/* 返回当前网关对外端口，0 = 未开启 */
BRIDGE_API int BRIDGE_CALL SW_GetRemoteDebugPort() {
    return g_lanPort.load();
}

/* 浏览器指纹：GBK JSON，字段见文档。必须在 SW_Init 之前调用以获得完整效果；
   就绪后调用也会在当前页立即执行一次（后续文档仍需重启生效）。 */
BRIDGE_API void BRIDGE_CALL SW_SetFingerprint(const char* fpJsonGbk) {
    if (!fpJsonGbk || !fpJsonGbk[0]) return;
    std::string j = GbkToUtf8(fpJsonGbk);
    std::wstring script = BuildFingerprintScript(j);
    std::string ua = JsonGetString(j, "userAgent");
    {
        std::lock_guard<std::mutex> lock(g_fpMutex);
        g_fpJson = j;
        g_fpScript = script;
    }
    if (!ua.empty()) {
        std::lock_guard<std::mutex> lock(g_configMutex);
        g_config.userAgent = Utf8ToWide(ua);   /* 同步真实请求头 UA */
    }
    if (g_ready && g_msgWnd) {
        UiCmd c;
        c.kind = UI_EXEC_SCRIPT;
        c.text = script;
        PostUiCmd(std::move(c));
        PostMessage(g_msgWnd, WM_APP_APPLY_CONFIG, 0, 0);
    }
}

/* ---------------- v4.3.1：Cookie 双格式解析 ----------------
   JSON 格式：{"name":...,"value":...} 或 [ {...}, {...} ]（批量）
   URL/Cookie 字符串格式（浏览器 DevTools 里直接复制的那一串）：
     "Cookie: sid=abc; token=xyz"
     "sid=abc; token=xyz"
     "sid=abc&token=xyz"                     ← URL query 风格，自动 URL 解码
     "sid=abc; Path=/; Domain=app.local; Max-Age=604800; HttpOnly; Secure; SameSite=Lax"
   属性段作用于最近一条 Cookie；属性出现在首条之前时作为后续默认值。 */
static std::string TrimCookie(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}
static std::string UrlDecodeCookie(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '+') { o += ' '; continue; }
        if (c == '%' && i + 2 < s.size() &&
            std::isxdigit((unsigned char)s[i + 1]) && std::isxdigit((unsigned char)s[i + 2])) {
            char h[3] = { s[i + 1], s[i + 2], 0 };
            o += (char)std::strtol(h, nullptr, 16);
            i += 2; continue;
        }
        o += c;
    }
    return o;
}
/* HTTP-date "Wed, 21 Oct 2026 07:28:00 GMT" -> Unix 秒；失败返回 -1 */
static double CookieHttpDateToUnix(const std::string& s) {
    char wd[8] = {}, mon[8] = {}, tz[8] = {};
    int d = 0, y = 0, hh = 0, mm = 0, ss = 0;
    if (std::sscanf(s.c_str(), "%3[A-Za-z], %d %3[A-Za-z] %d %d:%d:%d %3[A-Za-z]",
                    wd, &d, mon, &y, &hh, &mm, &ss, tz) < 7) return -1;
    static const char* kMon[] = { "jan","feb","mar","apr","may","jun",
                                  "jul","aug","sep","oct","nov","dec" };
    std::string ml = LowerCopy(mon);
    int mo = 0;
    for (int i = 0; i < 12; ++i) if (ml == kMon[i]) { mo = i + 1; break; }
    if (!mo || y < 1970 || d < 1 || d > 31) return -1;
    long long yy = y - (mo <= 2 ? 1 : 0);
    long long era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400);
    unsigned doy = (153u * (unsigned)(mo + (mo > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    long long days = era * 146097 + (long long)doe - 719468;
    return (double)(days * 86400 + hh * 3600 + mm * 60 + ss);
}
/* 单条 JSON 对象 -> CookieSpec */
static bool ParseCookieJsonOne(const std::string& j, CookieSpec& c,
                               const std::wstring& defDomain = L"",
                               const std::wstring& defPath = L"/") {
    c = CookieSpec();
    c.name   = Utf8ToWide(JsonGetString(j, "name"));
    c.value  = Utf8ToWide(JsonGetString(j, "value"));
    c.domain = Utf8ToWide(JsonGetString(j, "domain"));
    c.path   = Utf8ToWide(JsonGetString(j, "path"));
    if (c.domain.empty()) c.domain = defDomain;
    if (c.path.empty())   c.path   = defPath.empty() ? L"/" : defPath;
    if (c.name.empty()) return false;
    if (FindKey(j, "expires") != std::string::npos)
        c.expires = (double)JsonGetInt(j, "expires");
    c.httpOnly = JsonGetBool(j, "httpOnly", 0) ? TRUE : FALSE;
    c.secure   = JsonGetBool(j, "secure", 0) ? TRUE : FALSE;
    if (FindKey(j, "sameSite") != std::string::npos)
        c.sameSite = JsonGetInt(j, "sameSite");
    return true;
}
/* 从 JSON 数组文本里切出顶层 {...} 对象（跳过字符串内括号） */
static std::vector<std::string> CookieJsonArrayItems(const std::string& j) {
    std::vector<std::string> out;
    int depth = 0;
    bool inStr = false, esc = false;
    size_t start = std::string::npos;
    for (size_t i = 0; i < j.size(); ++i) {
        char c = j[i];
        if (inStr) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') { inStr = true; continue; }
        if (c == '{') { if (depth == 0) start = i; ++depth; }
        else if (c == '}') {
            --depth;
            if (depth == 0 && start != std::string::npos) {
                out.push_back(j.substr(start, i - start + 1));
                start = std::string::npos;
            }
        }
    }
    return out;
}
/* 解析 Cookie/URL 字符串；isQuery 回传是否走了 URL query 风格 */
static std::vector<CookieSpec> ParseCookieString(const std::string& raw,
        const std::wstring& defDomain, const std::wstring& defPath, bool* isQuery) {
    std::vector<CookieSpec> out;
    std::string s = TrimCookie(raw);
    std::string low = LowerCopy(s.substr(0, 12));
    size_t colon = low.find(':');
    if (colon != std::string::npos &&
        (low.compare(0, colon, "cookie") == 0 || low.compare(0, colon, "set-cookie") == 0))
        s = TrimCookie(s.substr(colon + 1));
    bool query = false;
    char sep = ';';
    if (s.find(';') == std::string::npos && s.find('&') != std::string::npos) {
        sep = '&'; query = true;
    }
    if (isQuery) *isQuery = query;

    std::wstring curDomain = defDomain;
    std::wstring curPath = defPath.empty() ? L"/" : defPath;
    std::vector<std::string> segs;
    size_t i = 0;
    while (true) {
        size_t j = s.find(sep, i);
        if (j == std::string::npos) j = s.size();
        segs.push_back(TrimCookie(s.substr(i, j - i)));
        if (j == s.size()) break;
        i = j + 1;
    }
    for (const auto& seg0 : segs) {
        /* 复制请求头时常连带粘进 "Device-Memory: 8" 之类的下一行，截断掉，
           避免污染 csm-hit 这类末尾 cookie 的值 */
        std::string seg = seg0;
        size_t nl = seg.find_first_of("\r\n");
        if (nl != std::string::npos) seg = seg.substr(0, nl);
        seg = TrimCookie(seg);
        if (seg.empty()) continue;
        size_t eq = seg.find('=');
        if (eq == std::string::npos) {
            std::string a = LowerCopy(seg);          /* 无值属性，如 Secure / HttpOnly */
            if (a == "secure" && !out.empty())   out.back().secure = TRUE;
            if (a == "httponly" && !out.empty()) out.back().httpOnly = TRUE;
            continue;
        }
        std::string key = LowerCopy(TrimCookie(seg.substr(0, eq)));
        std::string val = TrimCookie(seg.substr(eq + 1));
        if (!query && (key == "path" || key == "domain" || key == "expires" ||
                       key == "max-age" || key == "secure" || key == "httponly" ||
                       key == "samesite" || key == "priority" || key == "partitioned")) {
            if (key == "path" && !val.empty()) {
                curPath = Utf8ToWide(val);
                if (!out.empty()) out.back().path = curPath;
            } else if (key == "domain" && !val.empty()) {
                /* 保留前导点：".amazon.com" 是 domain cookie（含子域），
                   与 "amazon.com" 在 WebView2 里是两个不同的域 */
                curDomain = Utf8ToWide(val);
                if (!out.empty()) out.back().domain = curDomain;
            } else if (key == "expires" && !out.empty()) {
                double e = CookieHttpDateToUnix(val);
                if (e < 0 && !val.empty() && std::isdigit((unsigned char)val[0]))
                    e = (double)std::atoll(val.c_str());
                if (e >= 0) out.back().expires = e;
            } else if (key == "max-age" && !out.empty()) {
                out.back().expires = (double)(std::time(nullptr) + std::atoll(val.c_str()));
            } else if (key == "secure" && !out.empty())   out.back().secure = TRUE;
            else if (key == "httponly" && !out.empty())   out.back().httpOnly = TRUE;
            else if (key == "samesite" && !out.empty()) {
                std::string v = LowerCopy(val);
                out.back().sameSite = (v == "none") ? 0 : (v == "strict" ? 2 : 1);
            }
            continue;
        }
        std::string name  = query ? UrlDecodeCookie(TrimCookie(seg.substr(0, eq))) : TrimCookie(seg.substr(0, eq));
        std::string value = query ? UrlDecodeCookie(val) : val;
        if (name.empty()) continue;
        CookieSpec c;
        c.name = Utf8ToWide(name);
        c.value = Utf8ToWide(value);
        c.domain = curDomain;
        c.path = curPath;
        out.push_back(c);
    }
    /* Domain= 属性可能写在串末尾，回填给所有还没拿到域名的条目；
       仍为空的条目由 ApplyCookiesToWebView 用起始 URL 兜底 */
    if (!curDomain.empty())
        for (auto& c : out) if (c.domain.empty()) c.domain = curDomain;
    return out;
}

static void QueueApplyCookies() {
    if (g_ready && g_msgWnd) {
        UiCmd c;
        c.kind = UI_APPLY_COOKIES;
        PostUiCmd(std::move(c));
    }
}
static void PushCookieSpecs(const std::vector<CookieSpec>& list) {
    if (list.empty()) return;
    {
        std::lock_guard<std::mutex> lock(g_cookieMutex);
        g_cookies.insert(g_cookies.end(), list.begin(), list.end());
    }
    QueueApplyCookies();
}
static void PushCookieSpec(const CookieSpec& c) {
    PushCookieSpecs(std::vector<CookieSpec>(1, c));
}

/* 通用 Cookie 入口（v4.3.1）：自动识别三种格式
   ① {...}            JSON 单条完整配置
   ② [ {...}, {...} ] JSON 数组批量
   ③ sid=abc; token=x URL/Cookie 字符串（含 & query 风格与 Set-Cookie 属性）
   JSON 字段 name / value / domain / path / expires(秒) /
   httpOnly(0/1) / secure(0/1) / sameSite(0=None,1=Lax,2=Strict) */
BRIDGE_API void BRIDGE_CALL SW_AddCookie(const char* cookieJsonGbk) {
    if (!cookieJsonGbk || !cookieJsonGbk[0]) return;
    std::string j = TrimCookie(GbkToUtf8(cookieJsonGbk));
    if (j.empty()) return;
    if (j[0] == '[') {
        std::vector<CookieSpec> list;
        for (const auto& item : CookieJsonArrayItems(j)) {
            CookieSpec c;
            if (ParseCookieJsonOne(item, c)) list.push_back(c);
        }
        PushCookieSpecs(list);
    } else if (j[0] == '{') {
        CookieSpec c;
        if (ParseCookieJsonOne(j, c)) PushCookieSpec(c);
    } else {
        PushCookieSpecs(ParseCookieString(j, L"", L"/", nullptr));
    }
}

/* URL / Cookie 字符串格式专用入口：可指定默认域名与路径。
   cookieStr 支持 "Cookie: a=1; b=2"、"a=1&b=2"、"a=1; Path=/; Max-Age=3600; HttpOnly"。
   domain 用主机名不带协议；path 传空自动用 "/"。串内的 Domain/Path 属性优先。 */
BRIDGE_API int BRIDGE_CALL SW_SetCookieString(const char* cookieStrGbk,
                                              const char* domainGbk, const char* pathGbk) {
    if (!cookieStrGbk || !cookieStrGbk[0]) return 0;
    std::wstring domain = Utf8ToWide(GbkToUtf8(domainGbk ? domainGbk : ""));
    std::wstring path   = Utf8ToWide(GbkToUtf8(pathGbk ? pathGbk : ""));
    if (path.empty()) path = L"/";
    std::string s = GbkToUtf8(cookieStrGbk);
    std::vector<CookieSpec> list = ParseCookieString(s, domain, path, nullptr);
    PushCookieSpecs(list);
    return (int)list.size();     /* 返回成功解析的 Cookie 条数，便于易语言里判断 */
}

/* 简易 Cookie：四项文本，path 传空自动用 "/" */
BRIDGE_API void BRIDGE_CALL SW_SetCookie(const char* name, const char* value,
                                        const char* domain, const char* path) {
    if (!name || !name[0]) return;
    CookieSpec c;
    c.name   = Utf8ToWide(GbkToUtf8(name));
    c.value  = Utf8ToWide(GbkToUtf8(value ? value : ""));
    c.domain = Utf8ToWide(GbkToUtf8(domain ? domain : ""));
    c.path   = Utf8ToWide(GbkToUtf8(path ? path : ""));
    if (c.path.empty()) c.path = L"/";
    PushCookieSpec(c);
}

/* 删除同名 Cookie（path 固定 "/"） */
BRIDGE_API void BRIDGE_CALL SW_DeleteCookies(const char* name, const char* domain) {
    CookieDelete d;
    d.name   = Utf8ToWide(GbkToUtf8(name ? name : ""));
    d.domain = Utf8ToWide(GbkToUtf8(domain ? domain : ""));
    d.path   = L"/";
    if (d.name.empty()) return;
    {
        std::lock_guard<std::mutex> lock(g_cookieMutex);
        g_cookieDeletes.push_back(d);
    }
    QueueApplyCookies();
}

/* 清空全部 Cookie（同时丢弃已排队的新增条目） */
BRIDGE_API void BRIDGE_CALL SW_ClearCookies() {
    g_cookieClear = 1;
    {
        std::lock_guard<std::mutex> lock(g_cookieMutex);
        g_cookies.clear();
        g_cookieDeletes.clear();
    }
    QueueApplyCookies();
}

/* ============================================================
 * v4.2：从内存字节集创建 HICON
 *   ICO 容器：解析 ICONDIR 取第一帧 → CreateIconFromResourceEx（零依赖）
 *   裸 PNG   ：CreateIconFromResourceEx 也接受 PNG 压缩图标帧
 *   PNG/JPG/GIF/BMP：动态加载 gdiplus.dll 的 flat API 解码
 *                    （不用 gdiplus.h / gdiplus.lib，避免 NOMINMAX 冲突与链接依赖）
 *   返回 nullptr = 格式不支持或数据损坏，易语言侧返回 0。
 * ============================================================ */
struct GdipStartupInputEx {
    UINT32 GdiplusVersion;
    void*  DebugEventCallback;
    BOOL   SuppressBackgroundThread;
    BOOL   SuppressExternalCodecs;
};

static HICON IconFromMemory(const void* data, int size) {
    if (!data || size < 4) return nullptr;
    const BYTE* p = (const BYTE*)data;

    if (size >= 22 && p[0] == 0 && p[1] == 0 && p[2] == 1 && p[3] == 0) {
        DWORD n = (DWORD)p[14] | ((DWORD)p[15] << 8)
                | ((DWORD)p[16] << 16) | ((DWORD)p[17] << 24);
        DWORD off = (DWORD)p[18] | ((DWORD)p[19] << 8)
                  | ((DWORD)p[20] << 16) | ((DWORD)p[21] << 24);
        if (n > 0 && off >= 22 && off + n <= (DWORD)size) {
            HICON h = CreateIconFromResourceEx((PBYTE)(p + off), n,
                TRUE, 0x00030000, 0, 0, LR_DEFAULTCOLOR);
            if (h) return h;
        }
    }
    if (size > 8 && p[0] == 0x89 && p[1] == 'P' && p[2] == 'N' && p[3] == 'G') {
        HICON h = CreateIconFromResourceEx((PBYTE)p, (DWORD)size,
            TRUE, 0x00030000, 0, 0, LR_DEFAULTCOLOR);
        if (h) return h;
    }

    HMODULE gdip = LoadLibraryW(L"gdiplus.dll");
    if (!gdip) return nullptr;
    typedef int  (WINAPI *PFN_START)(ULONG_PTR*, const void*, void*);
    typedef void (WINAPI *PFN_STOP)(ULONG_PTR);
    typedef int  (WINAPI *PFN_BMP)(IStream*, void**);
    typedef int  (WINAPI *PFN_HICON)(void*, HICON*);
    typedef int  (WINAPI *PFN_FREE)(void*);
    PFN_START fStart = (PFN_START)GetProcAddress(gdip, "GdiplusStartup");
    PFN_STOP  fStop  = (PFN_STOP)GetProcAddress(gdip, "GdiplusShutdown");
    PFN_BMP   fBmp   = (PFN_BMP)GetProcAddress(gdip, "GdipCreateBitmapFromStream");
    PFN_HICON fIcon  = (PFN_HICON)GetProcAddress(gdip, "GdipCreateHICONFromBitmap");
    PFN_FREE  fFree  = (PFN_FREE)GetProcAddress(gdip, "GdipDisposeImage");
    HICON result = nullptr;
    if (fStart && fStop && fBmp && fIcon && fFree) {
        IStream* stm = SHCreateMemStream(p, (UINT)size);
        if (stm) {
            GdipStartupInputEx si = {};
            si.GdiplusVersion = 1;
            ULONG_PTR token = 0;
            if (fStart(&token, &si, nullptr) == 0) {     /* 0 = GpStatus::Ok */
                void* bmp = nullptr;
                if (fBmp(stm, &bmp) == 0 && bmp) {
                    if (fIcon(bmp, &result) != 0) result = nullptr;
                    fFree(bmp);
                }
                fStop(token);
            }
            stm->Release();
        }
    }
    FreeLibrary(gdip);
    return result;
}

/* ============================================================
 * v4.1 内置标题栏导出（前 4 个必须在 SW_Init 之前调用）
 *
 *   SW_EnableTitleBar(1)             启用内置标题栏（自动去掉系统标题栏）
 *   SW_SetTitle("应用名称")          设置标题文字（同时改任务栏窗口标题）
 *   SW_SetTitleIcon("D:\\app\\a.ico") 设置标题栏图标（同时改任务栏图标）
 *   SW_SetTitleBarStyle(json)        设置高度/颜色/字体/按钮显隐
 *   SW_WindowCommand("minimize")     易语言侧主动发窗口命令（可在任何时候调用）
 * ============================================================ */

BRIDGE_API void BRIDGE_CALL SW_EnableTitleBar(int enable) {
    g_tbEnabled = enable != 0;
}

BRIDGE_API void BRIDGE_CALL SW_SetTitle(const char* titleGbk) {
    if (!titleGbk) return;
    g_tbTitle = Utf8ToWide(GbkToUtf8(titleGbk));
    HWND root = TbRoot();
    if (root && IsWindow(root)) SetWindowTextW(root, g_tbTitle.c_str());
    if (g_tbWnd && IsWindow(g_tbWnd)) InvalidateRect(g_tbWnd, nullptr, FALSE);
}

BRIDGE_API void BRIDGE_CALL SW_SetTitleIcon(const char* icoPathGbk) {
    if (!icoPathGbk || !icoPathGbk[0]) return;
    std::wstring p = Utf8ToWide(GbkToUtf8(icoPathGbk));
    HICON ico = (HICON)LoadImageW(nullptr, p.c_str(), IMAGE_ICON, 0, 0,
        LR_LOADFROMFILE | LR_DEFAULTSIZE);
    if (!ico) return;
    if (g_tbIcon) DestroyIcon(g_tbIcon);
    g_tbIcon = ico;
    HWND root = TbRoot();
    if (root && IsWindow(root)) {
        SendMessage(root, WM_SETICON, ICON_SMALL, (LPARAM)ico);
        SendMessage(root, WM_SETICON, ICON_BIG,   (LPARAM)ico);
    }
    if (g_tbWnd && IsWindow(g_tbWnd)) InvalidateRect(g_tbWnd, nullptr, FALSE);
}

BRIDGE_API void BRIDGE_CALL SW_SetTitleBarStyle(const char* jsonGbk) {
    if (!jsonGbk || !jsonGbk[0]) return;
    std::string j = GbkToUtf8(jsonGbk);
    /* v4.2 修复：JsonGetInt 找不到键会返回 0，原来 padLeft 的范围判断含 0，
       导致「没传 padLeft」时默认值 12 被静默改成 0 —— 这正是截图里图标贴边的原因。
       统一改成「先 FindKey 确认键存在，再 clamp 赋值」。 */
    auto getIntIf = [&](const char* key, int lo, int hi, int& dst) {
        if (FindKey(j, key) == std::string::npos) return;
        int x = JsonGetInt(j, key);
        if (x < lo) x = lo;
        if (x > hi) x = hi;
        dst = x;
    };
    getIntIf("height",          20, 80,   g_tbCfg.height);
    getIntIf("btnWidth",        24, 80,   g_tbCfg.btnWidth);
    getIntIf("iconSize",         8, 64,   g_tbCfg.iconSize);
    getIntIf("fontSize",         8, 32,   g_tbCfg.fontSize);
    getIntIf("padLeft",          0, 128,  g_tbCfg.padLeft);
    getIntIf("iconPadLeft",     -1, 128,  g_tbCfg.iconPadLeft);   /* -1 = 跟随 padLeft */
    getIntIf("titlePadLeft",     0, 128,  g_tbCfg.titlePadLeft);
    getIntIf("addressWidth",     0, 2000, g_tbCfg.addressWidth);  /* 0 = 占满剩余 */
    getIntIf("addressHeight",   16, 60,   g_tbCfg.addressHeight);
    getIntIf("addressRadius",    0, 40,   g_tbCfg.addressRadius);
    getIntIf("addressFontSize",  8, 32,   g_tbCfg.addressFontSize);
    getIntIf("addressPadLeft",   0, 64,   g_tbCfg.addressPadLeft);
    getIntIf("bottomBorderHeight", 1, 8, g_tbCfg.bottomBorderHeight);
    g_tbCfg.showMin   = JsonGetBool(j, "showMin",   g_tbCfg.showMin ? 1 : 0) != 0;
    g_tbCfg.showMax   = JsonGetBool(j, "showMax",   g_tbCfg.showMax ? 1 : 0) != 0;
    g_tbCfg.showClose = JsonGetBool(j, "showClose", g_tbCfg.showClose ? 1 : 0) != 0;
    g_tbCfg.showAddress = JsonGetBool(j, "showAddress", g_tbCfg.showAddress ? 1 : 0) != 0;
    g_tbCfg.showBottomBorder = JsonGetBool(j, "showBottomBorder", g_tbCfg.showBottomBorder ? 1 : 0) != 0;
    std::string c;
    bool colorChanged = false;
    c = JsonGetString(j, "bg");         if (!c.empty()) { g_tbCfg.bg = ParseColor(c, g_tbCfg.bg); colorChanged = true; }
    c = JsonGetString(j, "fg");         if (!c.empty()) g_tbCfg.fg = ParseColor(c, g_tbCfg.fg);
    c = JsonGetString(j, "hover");      if (!c.empty()) g_tbCfg.hover = ParseColor(c, g_tbCfg.hover);
    c = JsonGetString(j, "closeHover"); if (!c.empty()) g_tbCfg.closeHover = ParseColor(c, g_tbCfg.closeHover);
    c = JsonGetString(j, "border");     if (!c.empty()) g_tbCfg.border = ParseColor(c, g_tbCfg.border);
    c = JsonGetString(j, "font");       if (!c.empty()) g_tbCfg.font = Utf8ToWide(c);
    c = JsonGetString(j, "addressBg");  if (!c.empty()) g_tbCfg.addressBg = ParseColor(c, g_tbCfg.addressBg);
    c = JsonGetString(j, "addressFg");  if (!c.empty()) g_tbCfg.addressFg = ParseColor(c, g_tbCfg.addressFg);
    /* v4.2.1：显式指定边框/缝隙颜色；未指定时自动跟随标题栏 bg */
    c = JsonGetString(j, "borderColor");
    if (!c.empty()) {
        g_borderColor = ParseColor(c, g_borderColor);
        g_borderColorSet = true;
        colorChanged = true;
    }
    if (FindKey(j, "addressText") != std::string::npos)
        SetAddressText(Utf8ToWide(JsonGetString(j, "addressText")));
    /* v4.1.1：radius 作为 SW_SetWindowRadius 的别名，方便在样式里一并设置。
       必须先用 FindKey 判断键是否存在——JsonGetInt 找不到键会返回 0，
       直接赋值会把之前设好的圆角清掉。 */
    bool radiusChanged = (FindKey(j, "radius") != std::string::npos);
    if (radiusChanged) {
        int rv = JsonGetInt(j, "radius");
        if (rv < 0) rv = 0;
        if (rv > 64) rv = 64;
        g_cornerRadius = rv;
    }
    if (g_tbWnd && IsWindow(g_tbWnd)) {
        UpdateLayout(g_hostWnd);          /* 内部会 SyncAddressEdit */
        InvalidateRect(g_tbWnd, nullptr, FALSE);
    }
    if (g_addrEdit && IsWindow(g_addrEdit)) InvalidateRect(g_addrEdit, nullptr, FALSE);
    if ((radiusChanged || colorChanged) && g_msgWnd && IsWindow(g_msgWnd))
        PostMessage(g_msgWnd, WM_APP_APPLY_RADIUS, 0, 0);
    if (colorChanged) {
        if (g_hostWnd && IsWindow(g_hostWnd)) InvalidateRect(g_hostWnd, nullptr, TRUE);
        if (g_rootWnd && IsWindow(g_rootWnd) && g_rootWnd != g_hostWnd)
            InvalidateRect(g_rootWnd, nullptr, TRUE);
    }
}

/* 易语言侧主动触发：minimize / maximize / restore / close / drag（不区分大小写） */
BRIDGE_API void BRIDGE_CALL SW_WindowCommand(const char* actionGbk) {
    if (!actionGbk || !actionGbk[0]) return;
    std::string a = GbkToUtf8(actionGbk);
    for (auto& ch : a) if (ch >= 'A' && ch <= 'Z') ch += 32;
    int cmd = -1;
    if      (a == "minimize" || a == "min") cmd = 0;
    else if (a == "maximize" || a == "max") cmd = 1;
    else if (a == "close")                  cmd = 2;
    else if (a == "restore")                cmd = 3;
    else if (a == "drag")                   cmd = 4;
    if (cmd >= 0) PostWindowCommand(cmd);
}

/* ============================================================
 * v4.1.1 窗口圆角
 *   SW_SetWindowRadius(12)   圆角半径 12 逻辑像素（按 DPI 自动缩放），0 = 方角
 *
 * 必须在 SW_Init 之前调用一次；也可在就绪后再次调用即时生效。
 * Win11：走 DWM 合成层圆角（含系统阴影，WebView2 子窗口一起被裁，无锯齿）
 * Win10：回退 SetWindowRgn 裁剪（硬边、无阴影），拉伸/最大化自动重算
 * v4.2.1 起 Win11 下标题栏不再单独裁 RGN（避免与 DWM 圆角半径不一致露白边），
 * 圆角统一由顶层窗口处理；DWM 的 1px 边框色默认跟随标题栏 bg，可用
 * SW_SetBorderColor 或样式 borderColor 显式指定。
 * ============================================================ */
BRIDGE_API void BRIDGE_CALL SW_SetWindowRadius(int radius) {
    if (radius < 0) radius = 0;
    if (radius > 64) radius = 64;
    g_cornerRadius = radius;
    /* SW_Init 之前 g_msgWnd 还不存在，只存值，由 SW_Init 统一应用 */
    if (g_msgWnd && IsWindow(g_msgWnd))
        PostMessage(g_msgWnd, WM_APP_APPLY_RADIUS, 0, 0);
}

/* ============================================================
 * v4.2.1 圆角白边兜底：设置 DWM 边框 / 圆角缝隙颜色
 *   SW_SetBorderColor("#202124")
 * 不调用时自动取标题栏 bg（深色标题栏 → 深色边框，白色小角消失）。
 * 显式调用后，还会把宿主画板/顶层窗口的客户区底色刷成该色，
 * 这样即使圆角处留下 1px 缝隙，也不会露出易语言默认的白色背景。
 * 可在 SW_Init 之前或就绪后随时调用。
 * ============================================================ */
BRIDGE_API void BRIDGE_CALL SW_SetBorderColor(const char* colorGbk) {
    if (!colorGbk || !colorGbk[0]) return;
    g_borderColor = ParseColor(GbkToUtf8(colorGbk), g_borderColor);
    g_borderColorSet = true;
    if (g_msgWnd && IsWindow(g_msgWnd))
        PostMessage(g_msgWnd, WM_APP_APPLY_RADIUS, 0, 0);
    if (g_hostWnd && IsWindow(g_hostWnd)) InvalidateRect(g_hostWnd, nullptr, TRUE);
    if (g_rootWnd && IsWindow(g_rootWnd) && g_rootWnd != g_hostWnd)
        InvalidateRect(g_rootWnd, nullptr, TRUE);
}

/* ============================================================
 * v4.2 图标字节集 / 地址栏文本
 *   SW_SetTitleIconFromMemory(字节集, 长度)  成功返回 1
 *      易语言把图片放进 #图片常量 或变量字节集，不需要落地成 ico 文件。
 *      支持 ICO / PNG / JPG / GIF / BMP，同时改任务栏图标。
 *   SW_SetAddressText("...")  设置地址栏文本；传空文本恢复自动跟随 URL。
 * ============================================================ */
BRIDGE_API int BRIDGE_CALL SW_SetTitleIconFromMemory(const void* data, int size) {
    HICON ico = IconFromMemory(data, size);
    if (!ico) return 0;
    if (g_tbIcon) DestroyIcon(g_tbIcon);
    g_tbIcon = ico;
    HWND root = TbRoot();
    if (root && IsWindow(root)) {
        SendMessage(root, WM_SETICON, ICON_SMALL, (LPARAM)ico);
        SendMessage(root, WM_SETICON, ICON_BIG,   (LPARAM)ico);
    }
    if (g_tbWnd && IsWindow(g_tbWnd)) InvalidateRect(g_tbWnd, nullptr, FALSE);
    return 1;
}

BRIDGE_API void BRIDGE_CALL SW_SetAddressText(const char* textGbk) {
    SetAddressText(textGbk ? Utf8ToWide(GbkToUtf8(textGbk)) : L"");
}

BRIDGE_API void BRIDGE_CALL SW_Shutdown() {
    g_ready = false;
    StopCdpGateway();   /* v4.3：关闭局域网调试网关，释放监听端口 */

    /* v4.1：先恢复宿主窗口原 WndProc 并销毁标题栏，避免 DLL 卸载后残留钩子 */
    if (g_hostWnd && g_oldHostProc && IsWindow(g_hostWnd))
        SetWindowLongPtrW(g_hostWnd, GWLP_WNDPROC, (LONG_PTR)g_oldHostProc);
    g_oldHostProc = nullptr;
    /* v4.1.1：恢复顶层窗口 WndProc、清掉圆角 RGN，避免 DLL 卸载后残留钩子 */
    if (g_rootWnd && g_oldRootProc && IsWindow(g_rootWnd))
        SetWindowLongPtrW(g_rootWnd, GWLP_WNDPROC, (LONG_PTR)g_oldRootProc);
    g_oldRootProc = nullptr;
    if (g_rootWnd && IsWindow(g_rootWnd)) SetWindowRgn(g_rootWnd, nullptr, FALSE);
    g_useDwmCorner = false;
    g_borderColorSet = false;   /* v4.2.1：下次 Init 恢复自动取标题栏 bg */
    /* v4.2：地址栏资源先清，再销毁标题栏（Edit 是它的子窗口） */
    if (g_webview) g_webview->remove_SourceChanged(g_srcToken);
    if (g_addrEdit) { if (IsWindow(g_addrEdit)) DestroyWindow(g_addrEdit); g_addrEdit = nullptr; }
    if (g_addrFont)  { DeleteObject(g_addrFont);  g_addrFont  = nullptr; }
    if (g_addrBrush) { DeleteObject(g_addrBrush); g_addrBrush = nullptr; }
    g_addrText.clear();
    if (g_tbWnd) { if (IsWindow(g_tbWnd)) DestroyWindow(g_tbWnd); g_tbWnd = nullptr; }
    if (g_tbIcon) { DestroyIcon(g_tbIcon); g_tbIcon = nullptr; }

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
