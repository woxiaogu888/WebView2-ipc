/* ============================================================
 * bridge.js - 自研 WebView2Bridge 的前端桥（零依赖）
 *
 * 对外暴露与现有 SuperView/YisinWV 完全一致的接口：
 *   yisinwv.api(apiName, params, callback)
 *   superview.close() / minimize() / maximize()
 *   callE(apiName, params, opts) -> Promise
 * 因此现有登录页/业务页 HTML 一行都不用改。
 *
 * v2.0 新增（参考 JadeView 的工程做法）：
 *   1) 超时：callE 默认 10 秒未收到宿主回调则 reject，不再永久转圈
 *   2) 分片：params / result 超过 64K 字符自动切片，两端透明拼装
 *   3) 统计：window.bridgeStats 可查看 发送/接收/分片/超时 次数
 *
 * 引入方式：<script src="js/bridge.js"></script>（须在业务脚本之前）
 * ============================================================ */
(function () {
    'use strict';

    var CHUNK_UNITS = 64 * 1024;     // 单条消息最多 64K 字符，超出自动分片
    var DEFAULT_TIMEOUT = 10000;    // callE 默认超时(ms)，0 = 不超时

    var pending = Object.create(null);
    var seq = 1;
    var stats = { sent: 0, recv: 0, chunked: 0, timeout: 0 };
    window.bridgeStats = stats;

    function nativeAvailable() {
        return !!(window.chrome && window.chrome.webview && window.chrome.webview.postMessage);
    }

    function post(msg) {
        if (!nativeAvailable()) return false;
        window.chrome.webview.postMessage(msg);
        return true;
    }

    /* ---------- 发送：小包直发，大包分片 ----------
       首片带 api/callId/callback，后续片只带 seq/data/more。
       DLL 按 txId 累积，凑齐后当作一次普通调用派发给易语言。 */
    function postApi(apiName, callId, paramsStr) {
        var callback = 'cb_' + callId;

        if (paramsStr.length <= CHUNK_UNITS) {
            if (!post({ dir: 'e2h', type: 'api', callId: callId, api: apiName, params: paramsStr, callback: callback })) return false;
            stats.sent++;
            return true;
        }

        var txId = 'tx' + callId + '_' + (new Date().getTime());
        var n = 0;
        for (var p = 0; p < paramsStr.length;) {
            var end = Math.min(p + CHUNK_UNITS, paramsStr.length);
            if (end < paramsStr.length) {
                var code = paramsStr.charCodeAt(end - 1);
                if (code >= 0xD800 && code <= 0xDBFF) end--;   // 不切断 emoji 等代理对
            }
            var more = end < paramsStr.length;
            var msg = { dir: 'e2h', type: 'chunk', txId: txId, seq: n++, more: more, data: paramsStr.slice(p, end) };
            if (n === 1) { msg.api = apiName; msg.callId = callId; msg.callback = callback; }
            if (!post(msg)) return false;
            stats.chunked++;
            p = end;
        }
        stats.sent++;
        return true;
    }

    /* ---------- Cookie 状态管理 ---------- */
    var Auth = {
        set: function (name, value, hours) {
            hours = hours === undefined ? 24 : hours;
            document.cookie = name + '=' + encodeURIComponent(value) +
                '; max-age=' + (hours * 3600) + '; path=/; SameSite=Lax';
        },
        get: function (name) {
            var parts = ('; ' + document.cookie).split('; ' + name + '=');
            if (parts.length === 2) return decodeURIComponent(parts.pop().split(';').shift());
            return null;
        },
        remove: function (name) {
            document.cookie = name + '=; max-age=0; path=/';
        },
        isLoggedIn: function () {
            return this.get('isLoggedIn') === 'true';
        },
        logout: function () {
            this.remove('isLoggedIn');
            this.remove('token');
            this.remove('user');
            window.location.href = 'login.html';
        }
    };
    window.Auth = Auth;

    /* ---------- 自研 yisinwv 兼容层 ---------- */
    window.yisinwv = {
        /* 返回 callId，便于调用方做超时/取消 */
        api: function (apiName, params, callback) {
            var callId = seq++;
            if (typeof callback === 'function') pending[callId] = { cb: callback };

            var paramsStr = JSON.stringify(params || {});
            if (postApi(apiName, callId, paramsStr)) return callId;

            // 本地浏览器脱机调试分支：双击 HTML 也能跑
            delete pending[callId];
            console.warn('[本地模拟] yisinwv.api:', apiName, params);
            setTimeout(function () {
                var mock;
                if (apiName === 'user_login') {
                    mock = { code: 200, message: 'Login successful', token: 'mock_token_123456' };
                } else {
                    mock = { code: 200, message: '模拟调用成功', data: params };
                }
                if (typeof callback === 'function') callback(JSON.stringify(mock));
            }, 300);
            return callId;
        }
    };

    /* ---------- 自研 superview 兼容层 ----------
       窗口命令走独立的 type:'window' 通道，不经过易语言 API 入口，
       DLL 直接在 UI 线程操作宿主 HWND，网页端无需写任何易语言代码。
       v4.1 新增 drag / restore（配合内置标题栏或网页自绘标题栏使用）。 */
    window.superview = {
        close: function () { post({ dir: 'e2h', type: 'window', action: 'close' }); },
        minimize: function () { post({ dir: 'e2h', type: 'window', action: 'minimize' }); },
        maximize: function () { post({ dir: 'e2h', type: 'window', action: 'maximize' }); },
        restore: function () { post({ dir: 'e2h', type: 'window', action: 'restore' }); },
        drag: function () { post({ dir: 'e2h', type: 'window', action: 'drag' }); },
        /* v4.2：设置 DLL 内置地址栏文本；传空串恢复自动跟随当前 URL */
        setAddress: function (text) {
            post({ dir: 'e2h', type: 'address', text: String(text == null ? '' : text) });
        }
    };

    /* ---------- 接收宿主回调（含分片拼装） ---------- */
    function finish(callId, result) {
        var rec = pending[callId];
        if (!rec) return false;
        delete pending[callId];
        if (rec.timer) { clearTimeout(rec.timer); rec.timer = null; }
        rec.cb(result);   // result 为 JSON 文本或纯文本，由 callE 统一解析
        return true;
    }

    function onMessage(e) {
        var m = e.data;
        if (!m || m.dir !== 'h2e' || m.type !== 'callback') return;
        var rec = pending[m.callId];
        if (!rec) return;          // 已超时或已处理，直接丢弃
        stats.recv++;

        // 分片结果：带 total 且大于 1
        if (typeof m.total === 'number' && m.total > 1) {
            if (!rec.parts) { rec.parts = new Array(m.total); rec.got = 0; }
            if (rec.parts[m.seq] === undefined) { rec.parts[m.seq] = m.part; rec.got++; }
            if (rec.got < m.total) return;      // 还没收齐
            finish(m.callId, rec.parts.join(''));
            return;
        }
        finish(m.callId, m.result);
    }
    if (nativeAvailable()) {
        window.chrome.webview.addEventListener('message', onMessage);
    }

    /* ---------- Promise 包装（沿用原 callE 写法，新增超时） ----------
       callE(api, params)                      默认 10 秒超时
       callE(api, params, { timeout: 0 })      不超时
       callE(api, params, { timeout: 30000 })  30 秒超时
       全局可改：window.BRIDGE_TIMEOUT = 0 / 30000 */
    function callE(apiName, params, opts) {
        var timeout = (opts && opts.timeout !== undefined) ? opts.timeout
            : (window.BRIDGE_TIMEOUT !== undefined ? window.BRIDGE_TIMEOUT : DEFAULT_TIMEOUT);

        return new Promise(function (resolve, reject) {
            var callId = window.yisinwv.api(apiName, params || {}, function (result) {
                try {
                    resolve(typeof result === 'string' ? JSON.parse(result) : result);
                } catch (err) {
                    resolve(result);   // 兼容 "Login successful" 这类纯文本
                }
            });

            if (timeout > 0 && callId) {
                var rec = pending[callId];
                if (rec) {
                    rec.timer = setTimeout(function () {
                        delete pending[callId];
                        stats.timeout++;
                        var err = new Error('IPC timeout (' + timeout + 'ms): ' + apiName);
                        err.code = 'IPC_TIMEOUT';
                        reject(err);
                    }, timeout);
                }
            }
        });
    }
    window.callE = callE;

    function isOk(res) {
        if (typeof res === 'string') return /success/i.test(res);
        return !!(res && (res.code === 200 || res.code === '200' || res.success === true));
    }
    window.isOk = isOk;
})();
