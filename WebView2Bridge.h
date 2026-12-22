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

/* 主动执行 JS 脚本（任意线程可调用：内部投递到 UI 线程执行） */
BRIDGE_API void BRIDGE_CALL SW_ExecuteScript(const char* scriptGbk);

/* 导航到新地址（任意线程可调用） */
BRIDGE_API void BRIDGE_CALL SW_Navigate(const char* urlGbk);

/* 调整 WebView 在宿主窗口中的位置和大小（任意线程可调用） */
BRIDGE_API void BRIDGE_CALL SW_Resize(int x, int y, int width, int height);

/* 引擎是否就绪 */
BRIDGE_API int  BRIDGE_CALL SW_IsReady();

/* 返回 DLL 版本号（主*10000 + 次*100 + 修），用于确认加载的是最新 DLL。
 * 4.0.0 = 400（分片 / 超时 / 线程安全导出 / Shutdown 等待）
 * 4.1.0 = 410（内置标题栏）    4.1.1 = 411（窗口圆角）
 * 4.2.0 = 420（图标间距 / 字节集图标 / 内置地址栏）
 * 4.3.0 = 430（CDP 局域网网关 / 浏览器指纹 / 启动前预设 Cookie）
 * 4.3.1 = 431（Cookie 支持 JSON 对象/数组 + URL/Cookie 字符串两种格式）
 * 4.3.2 = 432（Cookie 空 domain 自动从起始 URL 推导 + 写入诊断日志） */
BRIDGE_API int  BRIDGE_CALL SW_GetVersion();

/* 大消息分片阈值，单位 KB，默认 128。
 * 前端 params 或易语言返回的 result 超过该大小时自动切片传输，
 * 两端桥自动拼装，业务代码完全无感知。传 0 关闭分片。 */
BRIDGE_API void BRIDGE_CALL SW_SetChunkSize(int kb);

/* ---------- 资源包（.wvpk）：把整个 web 目录打成一个文件 ----------
 * 页面从虚拟主机 https://app.local/ 加载，资源全部由 DLL 从内存返回：
 *   · html/js/css 不落地，用户看不到源码
 *   · 部署只需一个包文件
 *   · 走 https 虚拟主机，clipboard / fetch 等原生能力全可用
 *
 * 两个加载函数都必须在 SW_Init 之前调用；加载后包常驻内存，
 * 即便磁盘上的包文件之后被替换也不影响运行。
 *
 *   SW_LoadPack("D:\\app\\web.wvpk")            从文件加载，成功返回 1
 *   SW_LoadPackFromMemory(包字节集, 长度)  从内存字节集加载，成功返回 1
 *   SW_PackReady()                          1 = 已加载
 *   SW_SetPackKey("自定义密钥")            设置 v2 加密包密钥（可省略，用内置密钥）
 *
 * 加载包后，SW_Init 的 startUrl 若为空或是 file:// 路径，
 * 会自动改为 https://app.local/index.html，旧代码无需改动。
 */
BRIDGE_API int  BRIDGE_CALL SW_LoadPack(const char* packPathGbk);
BRIDGE_API int  BRIDGE_CALL SW_LoadPackFromMemory(const void* data, int size);
BRIDGE_API int  BRIDGE_CALL SW_PackReady();
BRIDGE_API void BRIDGE_CALL SW_SetPackKey(const char* key);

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
 *     "apiLog"          诊断日志      0=关闭 1=精简(默认,不记参数内容) 2=含参数预览
 *
 * SW_SetConfig(json)：批量设置 + 自定义 UA，需在 SW_Init 之前调用。
 *   JSON 字段同上，另加 "userAgent": "自定义UA字符串"。
 */
BRIDGE_API void BRIDGE_CALL SW_SetOption(const char* nameGbk, int value);
BRIDGE_API void BRIDGE_CALL SW_SetConfig(const char* configJsonGbk);

/* ---------- 开发 / 发布模式 ----------
 * 建议在 SW_Init 之前调用一次，一行切换整套安全策略。
 *
 *   SW_SetDevMode(1)  开发态：不做任何限制
 *   SW_SetDevMode(0)  发布态：
 *        · SW_SetDebugPort 直接失效，且已追加的调试参数会被剔除
 *        · 禁用开发者工具（F12 / 右键"检查"）
 *        · 禁用浏览器快捷键（防 Ctrl+Shift+I 绕过）
 *        · 诊断日志降为精简，参数内容（账号密码等）不落盘
 *
 * 不调用本函数时保持原有行为，向后兼容。
 */
BRIDGE_API void BRIDGE_CALL SW_SetDevMode(int enable);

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

/* ---------- v4.1 内置标题栏（参考 JadeView custom titlebar） ----------
 * 启用后 DLL 自动去掉宿主窗口的系统标题栏，在客户区顶部画一条原生标题栏：
 * 左侧图标 + 标题文字，右侧 最小化 / 最大化(还原) / 关闭，
 * 空白处可拖拽移动窗口，双击切换最大化。WebView2 自动占据剩余区域，
 * 网页端一行代码都不用写；窗口尺寸变化由 DLL 自动托管。
 *
 * 调用顺序（都在 SW_Init 之前，前 3 个可按任意顺序，Enable 必填）：
 *   SW_EnableTitleBar(1);
 *   SW_SetTitle("我的应用");
 *   SW_SetTitleIcon("D:\\app\\logo.ico");
 *   SW_SetTitleBarStyle("{\"height\":36,\"bg\":\"#202124\",\"fg\":\"#E8EAED\"}");
 *   SW_Init(...);
 *
 * SW_WindowCommand 可在任何时候调用，易语言侧也能主动发窗口命令：
 *   "minimize" / "maximize" / "restore" / "close" / "drag"
 */
BRIDGE_API void BRIDGE_CALL SW_EnableTitleBar(int enable);
BRIDGE_API void BRIDGE_CALL SW_SetTitle(const char* titleGbk);
BRIDGE_API void BRIDGE_CALL SW_SetTitleIcon(const char* icoPathGbk);
BRIDGE_API void BRIDGE_CALL SW_SetTitleBarStyle(const char* styleJsonGbk);
BRIDGE_API void BRIDGE_CALL SW_WindowCommand(const char* actionGbk);

/* ---------- v4.1.1 窗口圆角 ----------
 *   SW_SetWindowRadius(12)  圆角半径（逻辑像素，按 DPI 缩放），0 = 恢复方角，最大 64
 *
 * 必须在 SW_Init 之前调用；就绪后再次调用可即时生效。
 * Win11 (build>=22000)：DwmSetWindowAttribute(DWMWA_WINDOW_CORNER_PREFERENCE)，
 *   DWM 在合成层裁剪整个窗口树（含 WebView2 子窗口），带系统阴影、无锯齿。
 * Win10 及以下：自动回退 SetWindowRgn(CreateRoundRectRgn)，父窗口区域裁剪子窗口，
 *   四角同样不露方角；拉伸 / 最大化 / 还原时 DLL 自动重算，最大化时自动撤掉裁剪。
 * v4.2.1 起 Win11 下标题栏保持矩形（圆角由 DWM 统一裁，避免半径不一致露白边），
 * 仅 Win10 RGN 回退路径会给标题栏补上方两角。
 * 也可在 SW_SetTitleBarStyle 的 JSON 里用 "radius" 字段一并设置。
 */
BRIDGE_API void BRIDGE_CALL SW_SetWindowRadius(int radius);

/* ---------- v4.2.1 圆角白边修复 ----------
 * SW_SetBorderColor("#202124")
 *   设置 DWM 的 1px 窗口边框颜色 + 圆角缝隙/画板底色。
 *   不调用时自动取标题栏 bg（深色标题栏 → 深色边框，白色小角消失）。
 *   显式调用后会把宿主画板/顶层窗口客户区底色刷成该色，
 *   即使圆角处留下 1px 缝隙也不会露出易语言默认白色背景。
 *   也可在 SW_SetTitleBarStyle 的 JSON 里用 "borderColor" 字段设置。
 * 可在 SW_Init 之前或就绪后随时调用。
 */
BRIDGE_API void BRIDGE_CALL SW_SetBorderColor(const char* colorGbk);

/* ---------- v4.2.2 标题栏底部分隔线 ----------
 * 默认不画（标题栏与内容区直接衔接）。
 * 需要时在 SW_SetTitleBarStyle 的 JSON 里设 "showBottomBorder":1，
 * 粗细 "bottomBorderHeight":1~8，颜色沿用 "border":"#RRGGBB"。
 */


/* ---------- v4.2 图标字节集 / 内置地址栏 ----------
 * SW_SetTitleIconFromMemory(字节集, 长度)  成功返回 1，失败返回 0
 *   易语言把图片（ICO/PNG/JPG/GIF/BMP）放进 #图片常量 或字节集变量直接传进来，
 *   不用先落地成 .ico 文件；同时会改任务栏图标。首参必须声明为「字节集型」。
 * SW_SetAddressText("文本")  设置地址栏显示文本；传空串恢复自动跟随当前 URL。
 *
 * 内置地址栏由 SW_SetTitleBarStyle 的 JSON 控制：
 *   showAddress(1/0), addressWidth(0=自适应), addressHeight, addressRadius,
 *   addressFontSize, addressPadLeft, addressBg("#RRGGBB"), addressFg, addressText
 * 可输入网址并回车导航，页面内跳转时 URL 由 DLL 自动同步。
 *
 * 标题栏左侧间距：padLeft（整体左内边距）、iconPadLeft（图标单独左边距，
 * -1=跟随 padLeft）、titlePadLeft（图标与标题文字间距）。
 */
BRIDGE_API int  BRIDGE_CALL SW_SetTitleIconFromMemory(const void* data, int size);
BRIDGE_API void BRIDGE_CALL SW_SetAddressText(const char* textGbk);

/* ---------- v4.3-a CDP 局域网网关 ----------
 * Chromium 128+ / Edge 154 已忽略 --remote-debugging-address=0.0.0.0，
 * DevTools HTTP 服务永远只监听 127.0.0.1，所以加浏览器参数没用。
 * DLL 内置一个轻量 TCP 网关解决：
 *     0.0.0.0:<lanPort>  ->  127.0.0.1:<内部端口>
 * 并把 /json/version、/json/list 响应里的 127.0.0.1:<内部端口>
 * 改写成客户端实际访问的 <局域网IP>:<lanPort>，
 * 这样另一台机器的 DevTools / CDP 工具才能完整连上。
 *
 *   SW_SetRemoteDebug(9233)   监听 0.0.0.0:9233；传 0 关闭
 *   SW_GetRemoteDebugPort()   返回当前对外端口，0 = 未开启
 *
 * 内部 CDP 端口由 SW_SetDebugPort 指定（未调用时自动 9233），
 * 若与对外端口相同会自动错开一位。必须在 SW_Init 之前调用，
 * 发布态 SW_SetDevMode(0) 下直接忽略。
 *
 * 安全提示：局域网暴露 CDP 等于把浏览器的完全控制权交出去，
 * 只可在可信内网的开发阶段使用，发布前务必关闭。
 */
BRIDGE_API void BRIDGE_CALL SW_SetRemoteDebug(int lanPort);
BRIDGE_API int  BRIDGE_CALL SW_GetRemoteDebugPort();

/* ---------- v4.3-b 浏览器指纹 ----------
 * SW_SetFingerprint(json)  传入 GBK JSON，生成在「每个文档创建前」注入的脚本，
 * 用 Object.defineProperty 覆盖 navigator / screen / Intl / WebGL 等只读属性。
 * 可选字段：
 *   userAgent, platform, vendor, vendorSub, productSub, language,
 *   languages("zh-CN,zh" 或 JS 数组), plugins, doNotTrack,
 *   hardwareConcurrency, deviceMemory, maxTouchPoints, webdriver(0/1),
 *   screenWidth, screenHeight, availWidth, availHeight, colorDepth,
 *   pixelDepth, devicePixelRatio, timezone("Asia/Shanghai"),
 *   timezoneOffset(-480), webglVendor, webglRenderer, customScript(任意JS)
 * userAgent 会同步写进 ICoreWebView2Settings2，保证 HTTP 请求头与
 * navigator.userAgent 一致。必须在 SW_Init 之前调用；就绪后调用会在
 * 当前页立即执行一次，但后续文档仍需重启才生效。
 */
BRIDGE_API void BRIDGE_CALL SW_SetFingerprint(const char* fpJsonGbk);

/* ---------- v4.3-c 启动前预设 Cookie ----------
 * 在 Controller 完成、Navigate 之前通过 ICoreWebView2CookieManager 写入，
 * 首页请求即可带上；也可在就绪后调用（内部投递到 UI 线程，线程安全）。
 * domain 用主机名（如 "app.local" 或 "example.com"），path 默认 "/"。
 *
 *   SW_AddCookie(json)  通用入口，自动识别三种格式：
 *     ① {"name":"sid","value":"xxx","domain":"app.local","path":"/",
 *        "expires":1766000000,"httpOnly":1,"secure":0,"sameSite":1}
 *     ② [ {...}, {...} ]                    JSON 数组批量
 *     ③ "Cookie: sid=xxx; token=yyy"        URL/Cookie 字符串
 *     sameSite: 0=None, 1=Lax(默认), 2=Strict
 *   SW_SetCookieString(str, domain, path) URL/Cookie 字符串专用，返回解析条数
 *     支持 "Cookie: a=1; b=2"、"a=1&b=2"（URL 解码）、
 *     "a=1; Path=/; Domain=.app.local; Max-Age=3600; HttpOnly; Secure; SameSite=Lax"
 *   domain 留空时（含 SW_AddCookie 字符串格式）会自动取起始 URL 的主机名，
 *     www.xxx.com 会推导成 .xxx.com；写入结果看 WebViewData\sw_cookie_log.txt
 *   SW_SetCookie(name, value, domain, path)  简易四项
 *   SW_DeleteCookies(name, domain)           删除同名 Cookie（path "/"）
 *   SW_ClearCookies()                        清空全部
 */
BRIDGE_API void BRIDGE_CALL SW_AddCookie(const char* cookieJsonGbk);
BRIDGE_API int  BRIDGE_CALL SW_SetCookieString(const char* cookieStrGbk,
                                               const char* domainGbk, const char* pathGbk);
BRIDGE_API void BRIDGE_CALL SW_SetCookie(const char* name, const char* value,
                                        const char* domain, const char* path);
BRIDGE_API void BRIDGE_CALL SW_DeleteCookies(const char* name, const char* domain);
BRIDGE_API void BRIDGE_CALL SW_ClearCookies();

/* 释放资源 */
BRIDGE_API void BRIDGE_CALL SW_Shutdown();
