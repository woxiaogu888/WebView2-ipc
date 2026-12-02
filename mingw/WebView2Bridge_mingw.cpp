/*
 * WebView2Bridge_mingw.cpp - MinGW-w64 交叉编译专用版本
 *
 * 与原版的区别：
 *   1. 去掉 WRL (ComPtr/Callback)，改为手写 COM 接口实现回调
 *   2. 动态加载 WebView2Loader.dll (GetProcAddress)，不链接 .lib
 *   3. 可在 Ubuntu 上用 i686-w64-mingw32-g++ 交叉编译出 32 位 DLL
 *
 * 编译：见同目录 Makefile / build-ubuntu.sh
 */
#define WEBVIEW2BRIDGE_EXPORTS
#include "../WebView2Bridge.h"

#include <windows.h>
#include <unknwn.h>
#include <string>
#include <deque>
#include <mutex>
#include <atomic>
#include <cstdlib>

#include "WebView2.h"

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

/* ---------------- 极简 JSON ---------------- */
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
            else if (e == 'u') { if (p + 4 <= s.size()) { p += 4; out += '?'; } }
            else out += e;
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

#define WM_APP_API_DISPATCH    (WM_APP + 1)
#define WM_APP_FLUSH_CALLBACK  (WM_APP + 2)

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

static LRESULT CALLBACK MsgWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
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
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MsgWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"WebView2BridgeMsgWnd";
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    g_msgWnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    return g_msgWnd != nullptr;
}

/* ============================================================
 * 手写 COM 回调类（替代 WRL::Callback）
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
            g_webview->AddWebMessageReceived(h, &g_msgToken);
            h->Release();
            RECT rc = {};
            GetClientRect(g_hostWnd, &rc);
            g_controller->put_Bounds(rc);
            g_webview->Navigate(g_startUrl.c_str());
            g_ready = true;
        }
        return S_OK;
    }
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

/* ---------------- 动态加载 WebView2Loader.dll ---------------- */
typedef HRESULT (STDAPICALLTYPE *PFN_CreateEnv)(
    LPCWSTR browserExecutableFolder,
    LPCWSTR userDataFolder,
    ICoreWebView2EnvironmentOptions* environmentOptions,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler* handler);

static PFN_CreateEnv GetCreateEnvFn() {
    HMODULE h = LoadLibraryW(L"WebView2Loader.dll");
    if (!h) return nullptr;
    return reinterpret_cast<PFN_CreateEnv>(GetProcAddress(h, "CreateCoreWebView2EnvironmentWithOptions"));
}

/* ---------------- 导出函数 ---------------- */
BRIDGE_API int BRIDGE_CALL SW_Init(HWND hostWnd, const char* userDataDirGbk, const char* startUrlGbk) {
    if (!hostWnd || !IsWindow(hostWnd)) return 0;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    g_hostWnd = hostWnd;
    std::wstring udf = Utf8ToWide(GbkToUtf8(userDataDirGbk ? userDataDirGbk : ""));
    g_startUrl = Utf8ToWide(GbkToUtf8(startUrlGbk ? startUrlGbk : ""));
    if (!udf.empty()) CreateDirectoryW(udf.c_str(), nullptr);
    if (!CreateMsgWindow()) return 0;

    PFN_CreateEnv pfn = GetCreateEnvFn();
    if (!pfn) return 0;

    EnvCompletedHandler* h = new EnvCompletedHandler();
    HRESULT hr = pfn(nullptr, udf.empty() ? nullptr : udf.c_str(), nullptr, h);
    h->Release();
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

BRIDGE_API void BRIDGE_CALL SW_Shutdown() {
    g_ready = false;
    g_dispatcher = nullptr;
    if (g_webview) { g_webview->Release(); g_webview = nullptr; }
    if (g_controller) { g_controller->Release(); g_controller = nullptr; }
    if (g_env) { g_env->Release(); g_env = nullptr; }
    if (g_msgWnd) { DestroyWindow(g_msgWnd); g_msgWnd = nullptr; }
}
