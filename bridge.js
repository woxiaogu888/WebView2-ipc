/* ============================================================
 * bridge.js - 自研 WebView2Bridge 的前端桥（零依赖）
 *
 * 对外暴露与现有 SuperView/YisinWV 完全一致的接口：
 *   yisinwv.api(apiName, params, callback)
 *   superview.close() / minimize() / maximize()
 * 因此现有登录页/业务页 HTML 一行都不用改。
 *
 * 引入方式：<script src="js/bridge.js"></script>（须在业务脚本之前）
 * ============================================================ */
(function () {
    'use strict';

    var pending = Object.create(null);
    var seq = 1;

    function nativeAvailable() {
        return !!(window.chrome && window.chrome.webview && window.chrome.webview.postMessage);
    }

    function post(msg) {
        if (!nativeAvailable()) return false;
        window.chrome.webview.postMessage(msg);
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
        api: function (apiName, params, callback) {
            var callId = seq++;
            if (typeof callback === 'function') pending[callId] = callback;

            var msg = {
                dir: 'e2h',
                type: 'api',
                callId: callId,
                api: apiName,
                params: JSON.stringify(params || {}),
                callback: 'cb_' + callId
            };

            if (post(msg)) return;

            // 本地浏览器脱机调试分支：双击 HTML 也能跑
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
        }
    };

    /* ---------- 自研 superview 兼容层 ---------- */
    window.superview = {
        close: function () { post({ dir: 'e2h', type: 'window', action: 'close' }); },
        minimize: function () { post({ dir: 'e2h', type: 'window', action: 'minimize' }); },
        maximize: function () { post({ dir: 'e2h', type: 'window', action: 'maximize' }); }
    };

    /* ---------- 接收宿主回调 ---------- */
    function onMessage(e) {
        var m = e.data;
        if (!m || m.dir !== 'h2e' || m.type !== 'callback') return;
        var cb = pending[m.callId];
        if (typeof cb === 'function') {
            delete pending[m.callId];
            cb(m.result); // result 为 JSON 文本或纯文本，由 callE 统一解析
        }
    }
    if (nativeAvailable()) {
        window.chrome.webview.addEventListener('message', onMessage);
    }

    /* ---------- Promise 包装（沿用原 callE 写法） ---------- */
    function callE(apiName, params, mock) {
        return new Promise(function (resolve) {
            window.yisinwv.api(apiName, params || {}, function (result) {
                try {
                    resolve(typeof result === 'string' ? JSON.parse(result) : result);
                } catch (err) {
                    resolve(result); // 兼容 "Login successful" 这类纯文本
                }
            });
        });
    }
    window.callE = callE;

    function isOk(res) {
        if (typeof res === 'string') return /success/i.test(res);
        return !!(res && (res.code === 200 || res.code === '200' || res.success === true));
    }
    window.isOk = isOk;
})();
