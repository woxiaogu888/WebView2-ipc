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
#include <string>
#include <deque>
#include <mutex>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <cstdio>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")

#define WM_APP_API_DISPATCH    (WM_APP + 1)
#define WM_APP_FLUSH_CALLBACK  (WM_APP + 2)
#define WM_APP_APPLY_CONFIG    (WM_APP + 3)

static HWND g_hostWnd = nullptr;
static HWND g_msgWnd = nullptr;
static std::wstring g_startUrl;
static ICoreWebView2Environment* g_env = nullptr;
static ICoreWebView2Controller* g_controller = nullptr;
static ICoreWebView2* g_webview = nullptr;
static EventRegistrationToken g_msgToken;
static ApiDispatcher g_dispatcher = nullptr;
static std::atomic<int> g_sessionId{ 1 };
static std::atomic<bool> g_ready{ false };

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

/* ---------------- 极简 JSON 字段读取（够桥接协议用，零依赖） ---------------- */
static void SkipWs(const std::string& s, size_t& p) {
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) ++p;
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
            else if (e == 'u') {
                if (p + 4 <= s.size()) { p += 4; out += '?'; }
            } else out += e;
        } else out += c;
    }
    return out;
}
static size_t FindKey(const std::string& json, const char* key) {
    std::string needle = std::string("\"") + key + "\"";
    size_t p = json.find(needle);
    if (p == std::string::npos) return std::string::npos;
    p += needle.size();
    SkipWs(json, p);
    if (p < json.size() && json[p] == ':') ++p;
    SkipWs(json, p);
    return p;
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
        {
            std::lock_guard<std::mutex> lock(g_apiMutex);
            g_apiQueue.push_back(std::move(t));
        }
        if (g_msgWnd) PostMessage(g_msgWnd, WM_APP_API_DISPATCH, 0, 0);
    } else if (type == "window") {
        std::string action = JsonGetString(json, "action");
        if (action == "close") SendMessage(g_hostWnd, WM_CLOSE, 0, 0);
        else if (action == "minimize") ShowWindow(g_hostWnd, SW_MINIMIZE);
        else if (action == "maximize") ShowWindow(g_hostWnd, IsZoomed(g_hostWnd) ? SW_RESTORE : SW_MAXIMIZE);
    }
}

/* ---------------- 隐藏消息窗口：保证 UI 线程执行 ---------------- */
static LRESULT CALLBACK MsgWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_APP_APPLY_CONFIG) {
        ApplyConfigToWebView();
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
        if (g_webview) {
            for (const auto& t : batch) {
                std::string json = "{\"dir\":\"h2e\",\"type\":\"callback\",\"callId\":"
                    + std::to_string(t.contextId)
                    + ",\"callback\":\"" + JsonEscape(t.callbackName)
                    + "\",\"result\":\"" + JsonEscape(t.resultJson) + "\"}";
                std::wstring wide = Utf8ToWide(json);
                g_webview->PostWebMessageAsJson(wide.c_str());
            }
        }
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
    LPWSTR p = (LPWSTR)CoTaskMemAlloc((s.size() + 1) * sizeof(wchar_t));
    if (p) memcpy(p, s.c_str(), (s.size() + 1) * sizeof(wchar_t));
    return p;
}

class EnvOptions : public ICoreWebView2EnvironmentOptions {
    LONG ref_;
public:
    EnvOptions() : ref_(1) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2EnvironmentOptions) {
            *ppv = static_cast<ICoreWebView2EnvironmentOptions*>(this);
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
    /* 关键：把累积的参数返回给 Loader */
    HRESULT STDMETHODCALLTYPE get_AdditionalBrowserArguments(LPWSTR* value) override {
        if (!value) return E_POINTER;
        std::wstring args;
        { std::lock_guard<std::mutex> lock(g_browserArgsMutex); args = g_browserArgs; }
        *value = AllocComString(args);   /* 空串也返回有效指针 */
        return *value ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE put_AdditionalBrowserArguments(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Language(LPWSTR* value) override {
        if (!value) return E_POINTER;
        *value = AllocComString(L"");    /* 空串，不是 nullptr */
        return *value ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE put_Language(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_TargetCompatibleBrowserVersion(LPWSTR* value) override {
        if (!value) return E_POINTER;
        *value = AllocComString(L"");    /* 空串，不是 nullptr */
        return *value ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE put_TargetCompatibleBrowserVersion(LPCWSTR) override { return S_OK; }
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
    std::wstring udf = Utf8ToWide(GbkToUtf8(userDataDirGbk ? userDataDirGbk : ""));
    g_startUrl = Utf8ToWide(GbkToUtf8(startUrlGbk ? startUrlGbk : ""));
    if (!udf.empty()) CreateDirectoryW(udf.c_str(), nullptr);
    if (!CreateMsgWindow()) return 0;

    /* 环境级参数（调试端口/代理/自定义参数）必须在创建环境时传入。
       新版 WebView2 忽略环境变量，改用 ICoreWebView2EnvironmentOptions 显式传参。
       同时保留环境变量设置，兼容旧版 WebView2。 */
    {
        std::lock_guard<std::mutex> lock(g_browserArgsMutex);
        if (!g_browserArgs.empty())
            SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", g_browserArgs.c_str());
    }

    EnvOptions* options = new EnvOptions();   /* 故意不 Release：Loader 会长期持有 */
    EnvCompletedHandler* handler = new EnvCompletedHandler();
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, udf.empty() ? nullptr : udf.c_str(), options, handler);
    handler->Release();

    /* 诊断：初始化失败时把 HRESULT 写到缓存目录，下次可读出确切原因 */
    if (FAILED(hr) && !udf.empty()) {
        std::wstring diag = udf + L"\\sw_init_error.txt";
        FILE* f = _wfopen(diag.c_str(), L"w");
        if (f) {
            fwprintf(f, L"HRESULT=0x%08X\n", (unsigned)hr);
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

BRIDGE_API void BRIDGE_CALL SW_ExecuteScript(const char* scriptGbk) {
    if (!g_webview || !scriptGbk) return;
    std::wstring script = Utf8ToWide(GbkToUtf8(scriptGbk));
    g_webview->ExecuteScript(script.c_str(), nullptr);
}

BRIDGE_API void BRIDGE_CALL SW_Navigate(const char* urlGbk) {
    if (!g_webview || !urlGbk) return;
    g_webview->Navigate(Utf8ToWide(GbkToUtf8(urlGbk)).c_str());
}

BRIDGE_API void BRIDGE_CALL SW_Resize(int x, int y, int width, int height) {
    if (!g_controller) return;
    RECT rc = { x, y, x + width, y + height };
    g_controller->put_Bounds(rc);
}

BRIDGE_API int BRIDGE_CALL SW_IsReady() {
    return g_ready.load() ? 1 : 0;
}

/* 单项配置：name 为 ASCII 选项名（不区分大小写），value 0/1 */
BRIDGE_API void BRIDGE_CALL SW_SetOption(const char* nameGbk, int value) {
    if (!nameGbk) return;
    std::string name = GbkToUtf8(nameGbk);
    for (auto& c : name) if (c >= 'A' && c <= 'Z') c += 32;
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

/* 开启 CDP 远程调试端口。WebView2 要求配合 --remote-allow-origins=* 才允许外部连接 */
BRIDGE_API void BRIDGE_CALL SW_SetDebugPort(int port) {
    if (port <= 0 || port > 65535) return;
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
    g_dispatcher = nullptr;
    if (g_webview) { g_webview->Release(); g_webview = nullptr; }
    if (g_controller) { g_controller->Release(); g_controller = nullptr; }
    if (g_env) { g_env->Release(); g_env = nullptr; }
    if (g_msgWnd) { DestroyWindow(g_msgWnd); g_msgWnd = nullptr; }
}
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
#include <string>
#include <deque>
#include <mutex>
#include <atomic>
#include <cstdlib>
#include <cstring>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")

#define WM_APP_API_DISPATCH    (WM_APP + 1)
#define WM_APP_FLUSH_CALLBACK  (WM_APP + 2)
#define WM_APP_APPLY_CONFIG    (WM_APP + 3)

static HWND g_hostWnd = nullptr;
static HWND g_msgWnd = nullptr;
static std::wstring g_startUrl;
static ICoreWebView2Environment* g_env = nullptr;
static ICoreWebView2Controller* g_controller = nullptr;
static ICoreWebView2* g_webview = nullptr;
static EventRegistrationToken g_msgToken;
static ApiDispatcher g_dispatcher = nullptr;
static std::atomic<int> g_sessionId{ 1 };
static std::atomic<bool> g_ready{ false };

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

/* ---------------- 极简 JSON 字段读取（够桥接协议用，零依赖） ---------------- */
static void SkipWs(const std::string& s, size_t& p) {
    while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) ++p;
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
            else if (e == 'u') {
                if (p + 4 <= s.size()) { p += 4; out += '?'; }
            } else out += e;
        } else out += c;
    }
    return out;
}
static size_t FindKey(const std::string& json, const char* key) {
    std::string needle = std::string("\"") + key + "\"";
    size_t p = json.find(needle);
    if (p == std::string::npos) return std::string::npos;
    p += needle.size();
    SkipWs(json, p);
    if (p < json.size() && json[p] == ':') ++p;
    SkipWs(json, p);
    return p;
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
        {
            std::lock_guard<std::mutex> lock(g_apiMutex);
            g_apiQueue.push_back(std::move(t));
        }
        if (g_msgWnd) PostMessage(g_msgWnd, WM_APP_API_DISPATCH, 0, 0);
    } else if (type == "window") {
        std::string action = JsonGetString(json, "action");
        if (action == "close") SendMessage(g_hostWnd, WM_CLOSE, 0, 0);
        else if (action == "minimize") ShowWindow(g_hostWnd, SW_MINIMIZE);
        else if (action == "maximize") ShowWindow(g_hostWnd, IsZoomed(g_hostWnd) ? SW_RESTORE : SW_MAXIMIZE);
    }
}

/* ---------------- 隐藏消息窗口：保证 UI 线程执行 ---------------- */
static LRESULT CALLBACK MsgWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_APP_APPLY_CONFIG) {
        ApplyConfigToWebView();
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
        if (g_webview) {
            for (const auto& t : batch) {
                std::string json = "{\"dir\":\"h2e\",\"type\":\"callback\",\"callId\":"
                    + std::to_string(t.contextId)
                    + ",\"callback\":\"" + JsonEscape(t.callbackName)
                    + "\",\"result\":\"" + JsonEscape(t.resultJson) + "\"}";
                std::wstring wide = Utf8ToWide(json);
                g_webview->PostWebMessageAsJson(wide.c_str());
            }
        }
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
class EnvOptions : public ICoreWebView2EnvironmentOptions {
    LONG ref_;
public:
    EnvOptions() : ref_(1) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_ICoreWebView2EnvironmentOptions) {
            *ppv = static_cast<ICoreWebView2EnvironmentOptions*>(this);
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
    /* 关键：把累积的参数返回给 Loader */
    HRESULT STDMETHODCALLTYPE get_AdditionalBrowserArguments(LPWSTR* value) override {
        if (!value) return E_POINTER;
        std::wstring args;
        { std::lock_guard<std::mutex> lock(g_browserArgsMutex); args = g_browserArgs; }
        *value = args.empty() ? nullptr :
            (LPWSTR)CoTaskMemAlloc((args.size() + 1) * sizeof(wchar_t));
        if (*value) {
            if (args.empty()) **value = L'\0';
            else memcpy(*value, args.c_str(), (args.size() + 1) * sizeof(wchar_t));
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_AdditionalBrowserArguments(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Language(LPWSTR* value) override {
        if (!value) return E_POINTER;
        *value = nullptr; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_Language(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_TargetCompatibleBrowserVersion(LPWSTR* value) override {
        if (!value) return E_POINTER;
        *value = nullptr; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_TargetCompatibleBrowserVersion(LPCWSTR) override { return S_OK; }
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
    std::wstring udf = Utf8ToWide(GbkToUtf8(userDataDirGbk ? userDataDirGbk : ""));
    g_startUrl = Utf8ToWide(GbkToUtf8(startUrlGbk ? startUrlGbk : ""));
    if (!udf.empty()) CreateDirectoryW(udf.c_str(), nullptr);
    if (!CreateMsgWindow()) return 0;

    /* 环境级参数（调试端口/代理/自定义参数）必须在创建环境时传入。
       新版 WebView2 忽略环境变量，改用 ICoreWebView2EnvironmentOptions 显式传参。
       同时保留环境变量设置，兼容旧版 WebView2。 */
    {
        std::lock_guard<std::mutex> lock(g_browserArgsMutex);
        if (!g_browserArgs.empty())
            SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", g_browserArgs.c_str());
    }

    EnvOptions* options = new EnvOptions();
    EnvCompletedHandler* handler = new EnvCompletedHandler();
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, udf.empty() ? nullptr : udf.c_str(), options, handler);
    options->Release();   /* Loader 内部已 AddRef */
    handler->Release();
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

BRIDGE_API void BRIDGE_CALL SW_ExecuteScript(const char* scriptGbk) {
    if (!g_webview || !scriptGbk) return;
    std::wstring script = Utf8ToWide(GbkToUtf8(scriptGbk));
    g_webview->ExecuteScript(script.c_str(), nullptr);
}

BRIDGE_API void BRIDGE_CALL SW_Navigate(const char* urlGbk) {
    if (!g_webview || !urlGbk) return;
    g_webview->Navigate(Utf8ToWide(GbkToUtf8(urlGbk)).c_str());
}

BRIDGE_API void BRIDGE_CALL SW_Resize(int x, int y, int width, int height) {
    if (!g_controller) return;
    RECT rc = { x, y, x + width, y + height };
    g_controller->put_Bounds(rc);
}

BRIDGE_API int BRIDGE_CALL SW_IsReady() {
    return g_ready.load() ? 1 : 0;
}

/* 单项配置：name 为 ASCII 选项名（不区分大小写），value 0/1 */
BRIDGE_API void BRIDGE_CALL SW_SetOption(const char* nameGbk, int value) {
    if (!nameGbk) return;
    std::string name = GbkToUtf8(nameGbk);
    for (auto& c : name) if (c >= 'A' && c <= 'Z') c += 32;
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

/* 开启 CDP 远程调试端口。WebView2 要求配合 --remote-allow-origins=* 才允许外部连接 */
BRIDGE_API void BRIDGE_CALL SW_SetDebugPort(int port) {
    if (port <= 0 || port > 65535) return;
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
    g_dispatcher = nullptr;
    if (g_webview) { g_webview->Release(); g_webview = nullptr; }
    if (g_controller) { g_controller->Release(); g_controller = nullptr; }
    if (g_env) { g_env->Release(); g_env = nullptr; }
    if (g_msgWnd) { DestroyWindow(g_msgWnd); g_msgWnd = nullptr; }
}
