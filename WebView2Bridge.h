/*
 * WebView2Bridge - 自研易语言 WebView2 桥接 DLL
 * 完全自主实现 yisinwv.api + JSON + 异步回调协议，不依赖第三方封装库
 *
 * 编码约定（重要）：
 *   所有跨易语言边界的 char* 均为 GBK/ANSI（易语言"文本型"）
 *   DLL 内部与 WebView2 之间使用 UTF-8 / UTF-16
 *
 * 编译依赖：Microsoft.Web.WebView2 (NuGet) + Windows SDK
 * 调用约定：__stdcall，便于易语言直接声明
 */

#pragma once
#include <windows.h>

#ifdef WEBVIEW2BRIDGE_EXPORTS
#define BRIDGE_API extern "C" __declspec(dllexport)
#else
#define BRIDGE_API extern "C" __declspec(dllimport)
#endif

#define BRIDGE_CALL __stdcall

/*
 * 易语言统一入口子程序签名（5 参数，与现有 SuperView 事件子程序一致）
 *   sessionId    - 会话 ID（保留，兼容原协议）
 *   contextId    - 上下文 ID = 前端 callId，原样回传用于匹配 Promise
 *   apiName      - API 名称，如 "user_login"
 *   paramsJson   - 前端参数 JSON 文本（GBK），可直接用 类_json.解析()
 *   callbackName - 回调标识，如 "cb_12"，原样回传给 SW_Callback
 */
typedef void (BRIDGE_CALL *ApiDispatcher)(
    int sessionId,
    int contextId,
    const char* apiName,
    const char* paramsJson,
    const char* callbackName
);

/* 初始化：创建 WebView2 环境 + 控制器 + 消息桥。成功返回 1 */
BRIDGE_API int  BRIDGE_CALL SW_Init(HWND hostWnd, const char* userDataDirGbk, const char* startUrlGbk);

/* 注册唯一分发入口（只需调用一次） */
BRIDGE_API void BRIDGE_CALL SW_SetDispatcher(ApiDispatcher dispatcher);

/* 业务处理完毕后回调前端：resultJson 为 GBK 编码的 JSON 文本或纯文本 */
BRIDGE_API void BRIDGE_CALL SW_Callback(int sessionId, int contextId, const char* callbackName, const char* resultJson);

/* 主动执行 JS 脚本 */
BRIDGE_API void BRIDGE_CALL SW_ExecuteScript(const char* scriptGbk);

/* 导航到新地址 */
BRIDGE_API void BRIDGE_CALL SW_Navigate(const char* urlGbk);

/* 调整 WebView 在宿主窗口中的位置和大小 */
BRIDGE_API void BRIDGE_CALL SW_Resize(int x, int y, int width, int height);

/* 引擎是否就绪 */
BRIDGE_API int  BRIDGE_CALL SW_IsReady();

/* ---------- 启动配置（易语言友好） ----------
 *
 * SW_SetOption(name, value)：单项设置，推荐。可在 SW_Init 之前调用
 *   （初始化时自动应用），也可在就绪后随时调用立即生效。
 *   name 可选（不区分大小写）：
 *     "contextMenu"     右键菜单      1=允许 0=禁止（默认允许）
 *     "devTools"        开发者工具    1=允许 0=禁止（默认允许）
 *     "acceleratorKeys" 浏览器快捷键  1=允许 0=禁止（F12/Ctrl+Shift+I 等）
 *     "zoom"            缩放          1=允许 0=禁止（Ctrl+滚轮/双指）
 *     "statusBar"       状态栏        1=显示 0=隐藏
 *     "scriptDialogs"   alert/confirm 1=允许 0=禁止
 *
 * SW_SetConfig(json)：批量设置 + 自定义 UA，需在 SW_Init 之前调用。
 *   JSON 字段同上，另加 "userAgent": "自定义UA字符串"。
 */
BRIDGE_API void BRIDGE_CALL SW_SetOption(const char* nameGbk, int value);
BRIDGE_API void BRIDGE_CALL SW_SetConfig(const char* configJsonGbk);

/* ---------- 环境级配置（必须在 SW_Init 之前调用） ----------
 * 这些选项在 WebView2 环境创建后无法更改，务必在 SW_Init 前设置。
 *
 * SW_SetDebugPort(port)  : 开启 CDP 远程调试端口，如 9222。
 *                          设置后浏览器访问 http://127.0.0.1:9222 可审查页面。
 *                          传 0 表示不开启。
 * SW_SetProxy(url)       : 设置代理，如 "http://127.0.0.1:7890" 或 "socks5://127.0.0.1:1080"。
 *                          传空文本表示不用代理（直连）。
 * SW_SetBrowserArgs(args): 高级——直接追加任意 Chromium 命令行参数（空格分隔），
 *                          如 "--disable-gpu --ignore-certificate-errors"。
 *                          上面两个函数本质也是往这里追加参数。
 *
 * 缓存目录已经在 SW_Init 的 userDataDir 参数设置，无需额外函数。
 */
BRIDGE_API void BRIDGE_CALL SW_SetDebugPort(int port);
BRIDGE_API void BRIDGE_CALL SW_SetProxy(const char* proxyUrlGbk);
BRIDGE_API void BRIDGE_CALL SW_SetBrowserArgs(const char* extraArgsGbk);

/* 释放资源 */
BRIDGE_API void BRIDGE_CALL SW_Shutdown();
/*
 * WebView2Bridge - 自研易语言 WebView2 桥接 DLL
 * 完全自主实现 yisinwv.api + JSON + 异步回调协议，不依赖第三方封装库
 *
 * 编码约定（重要）：
 *   所有跨易语言边界的 char* 均为 GBK/ANSI（易语言"文本型"）
 *   DLL 内部与 WebView2 之间使用 UTF-8 / UTF-16
 *
 * 编译依赖：Microsoft.Web.WebView2 (NuGet) + Windows SDK
 * 调用约定：__stdcall，便于易语言直接声明
 */

#pragma once
#include <windows.h>

#ifdef WEBVIEW2BRIDGE_EXPORTS
#define BRIDGE_API extern "C" __declspec(dllexport)
#else
#define BRIDGE_API extern "C" __declspec(dllimport)
#endif

#define BRIDGE_CALL __stdcall

/*
 * 易语言统一入口子程序签名（5 参数，与现有 SuperView 事件子程序一致）
 *   sessionId    - 会话 ID（保留，兼容原协议）
 *   contextId    - 上下文 ID = 前端 callId，原样回传用于匹配 Promise
 *   apiName      - API 名称，如 "user_login"
 *   paramsJson   - 前端参数 JSON 文本（GBK），可直接用 类_json.解析()
 *   callbackName - 回调标识，如 "cb_12"，原样回传给 SW_Callback
 */
typedef void (BRIDGE_CALL *ApiDispatcher)(
    int sessionId,
    int contextId,
    const char* apiName,
    const char* paramsJson,
    const char* callbackName
);

/* 初始化：创建 WebView2 环境 + 控制器 + 消息桥。成功返回 1 */
BRIDGE_API int  BRIDGE_CALL SW_Init(HWND hostWnd, const char* userDataDirGbk, const char* startUrlGbk);

/* 注册唯一分发入口（只需调用一次） */
BRIDGE_API void BRIDGE_CALL SW_SetDispatcher(ApiDispatcher dispatcher);

/* 业务处理完毕后回调前端：resultJson 为 GBK 编码的 JSON 文本或纯文本 */
BRIDGE_API void BRIDGE_CALL SW_Callback(int sessionId, int contextId, const char* callbackName, const char* resultJson);

/* 主动执行 JS 脚本 */
BRIDGE_API void BRIDGE_CALL SW_ExecuteScript(const char* scriptGbk);

/* 导航到新地址 */
BRIDGE_API void BRIDGE_CALL SW_Navigate(const char* urlGbk);

/* 调整 WebView 在宿主窗口中的位置和大小 */
BRIDGE_API void BRIDGE_CALL SW_Resize(int x, int y, int width, int height);

/* 引擎是否就绪 */
BRIDGE_API int  BRIDGE_CALL SW_IsReady();

/* ---------- 启动配置（易语言友好） ----------
 *
 * SW_SetOption(name, value)：单项设置，推荐。可在 SW_Init 之前调用
 *   （初始化时自动应用），也可在就绪后随时调用立即生效。
 *   name 可选（不区分大小写）：
 *     "contextMenu"     右键菜单      1=允许 0=禁止（默认允许）
 *     "devTools"        开发者工具    1=允许 0=禁止（默认允许）
 *     "acceleratorKeys" 浏览器快捷键  1=允许 0=禁止（F12/Ctrl+Shift+I 等）
 *     "zoom"            缩放          1=允许 0=禁止（Ctrl+滚轮/双指）
 *     "statusBar"       状态栏        1=显示 0=隐藏
 *     "scriptDialogs"   alert/confirm 1=允许 0=禁止
 *
 * SW_SetConfig(json)：批量设置 + 自定义 UA，需在 SW_Init 之前调用。
 *   JSON 字段同上，另加 "userAgent": "自定义UA字符串"。
 */
BRIDGE_API void BRIDGE_CALL SW_SetOption(const char* nameGbk, int value);
BRIDGE_API void BRIDGE_CALL SW_SetConfig(const char* configJsonGbk);

/* 释放资源 */
BRIDGE_API void BRIDGE_CALL SW_Shutdown();
