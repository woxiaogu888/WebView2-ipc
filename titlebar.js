/* ============================================================
 * titlebar.js - 网页自绘标题栏组件（WebView2Bridge 专用）
 *
 * 两种标题栏二选一：
 *   A. DLL 内置原生标题栏（v4.1）：易语言调 SW_EnableTitleBar(1)，网页零改动
 *   B. 本组件：网页自己画，样式 100% 自由，旧版 DLL 也能用
 *
 * 用法（在 <head> 里、bridge.js 之后引入）：
 *   <script>window.TITLEBAR_CONFIG = { title:'我的应用', icon:'logo.png' };</script>
 *   <script src="js/bridge.js"></script>
 *   <script src="js/titlebar.js"></script>
 *
 * 提供：图标 / 名称 / 最小化 / 最大化(还原) / 关闭 / 拖拽 / 双击最大化
 * 依赖：bridge.js 的 window.superview（v4.1 的 drag 可选，缺失时回退 win_drag）
 * ============================================================ */
(function () {
    'use strict';

    /* 设为 false 可完全禁用本组件（改用 DLL 内置标题栏时） */
    if (window.TITLEBAR_CONFIG === false) return;
    var U = window.TITLEBAR_CONFIG || {};

    var cfg = {
        title: U.title || document.title || '应用',
        icon: U.icon || '',
        height: U.height || 36,
        bg: U.bg || '#f6f6f7',
        fg: U.fg || '#262628',
        hover: U.hover || '#e2e3e6',
        closeHover: U.closeHover || '#e81123',
        border: U.border || '#d6d7db',
        font: U.font || '-apple-system, BlinkMacSystemFont, "Microsoft YaHei", "Segoe UI", sans-serif',
        fontSize: U.fontSize || 13,
        showMin: U.showMin !== false,
        showMax: U.showMax !== false,
        showClose: U.showClose !== false
    };

    var SVG_NS = 'http://www.w3.org/2000/svg';
    function glyph(kind) {
        var s = document.createElementNS(SVG_NS, 'svg');
        s.setAttribute('viewBox', '0 0 10 10');
        s.setAttribute('width', '10');
        s.setAttribute('height', '10');
        s.style.display = 'block';
        var p;
        if (kind === 'min') {
            p = document.createElementNS(SVG_NS, 'path');
            p.setAttribute('d', 'M1 5.5 H9');
            p.setAttribute('stroke', 'currentColor');
            p.setAttribute('stroke-width', '1');
        } else if (kind === 'max') {
            p = document.createElementNS(SVG_NS, 'rect');
            p.setAttribute('x', '1.5'); p.setAttribute('y', '1.5');
            p.setAttribute('width', '7'); p.setAttribute('height', '7');
            p.setAttribute('fill', 'none');
            p.setAttribute('stroke', 'currentColor');
            p.setAttribute('stroke-width', '1');
        } else {
            p = document.createElementNS(SVG_NS, 'path');
            p.setAttribute('d', 'M1.5 1.5 L8.5 8.5 M8.5 1.5 L1.5 8.5');
            p.setAttribute('stroke', 'currentColor');
            p.setAttribute('stroke-width', '1');
        }
        s.appendChild(p);
        return s;
    }

    function makeButton(kind, text, action, isClose) {
        var b = document.createElement('div');
        b.className = '__sw_tb_btn__';
        b.title = text;
        b.setAttribute('role', 'button');
        b.style.cssText = 'width:46px;height:100%;display:flex;align-items:center;' +
            'justify-content:center;color:inherit;cursor:pointer;flex:none;';
        b.appendChild(glyph(kind));
        b.addEventListener('mouseenter', function () {
            b.style.background = isClose ? cfg.closeHover : cfg.hover;
            if (isClose) b.style.color = '#fff';
        });
        b.addEventListener('mouseleave', function () {
            b.style.background = 'transparent';
            b.style.color = 'inherit';
        });
        b.addEventListener('click', function (e) {
            e.stopPropagation();
            if (window.superview && typeof window.superview[action] === 'function')
                window.superview[action]();
        });
        /* 阻止按钮上的 mousedown 冒泡到标题栏，否则会误触发拖拽 */
        b.addEventListener('mousedown', function (e) { e.stopPropagation(); });
        return b;
    }

    function init() {
        if (document.getElementById('__sw_titlebar__')) return;

        /* 标题栏本体：fixed 置顶，内容区用 body margin-top 让位 */
        var bar = document.createElement('div');
        bar.id = '__sw_titlebar__';
        bar.style.cssText = 'position:fixed;top:0;left:0;right:0;z-index:2147483647;' +
            'height:' + cfg.height + 'px;display:flex;align-items:center;' +
            'background:' + cfg.bg + ';color:' + cfg.fg + ';' +
            'border-bottom:1px solid ' + cfg.border + ';' +
            'font:' + cfg.fontSize + 'px ' + cfg.font + ';' +
            'user-select:none;-webkit-user-select:none;cursor:default;' +
            'box-sizing:border-box;';

        var iconBox = document.createElement('div');
        iconBox.style.cssText = 'width:' + (cfg.height + 8) + 'px;height:100%;' +
            'display:flex;align-items:center;justify-content:center;flex:none;';
        var img = null;
        if (cfg.icon) {
            img = document.createElement('img');
            img.src = cfg.icon;
            img.alt = '';
            img.style.cssText = 'width:18px;height:18px;object-fit:contain;pointer-events:none;';
            iconBox.appendChild(img);
        }
        bar.appendChild(iconBox);

        var titleBox = document.createElement('div');
        titleBox.id = '__sw_tb_title__';
        titleBox.textContent = cfg.title;
        titleBox.style.cssText = 'flex:1;min-width:0;overflow:hidden;' +
            'white-space:nowrap;text-overflow:ellipsis;padding-left:2px;';
        bar.appendChild(titleBox);

        var btns = document.createElement('div');
        btns.style.cssText = 'display:flex;height:100%;flex:none;';
        if (cfg.showMin) btns.appendChild(makeButton('min', '最小化', 'minimize', false));
        if (cfg.showMax) btns.appendChild(makeButton('max', '最大化 / 还原', 'maximize', false));
        if (cfg.showClose) btns.appendChild(makeButton('close', '关闭', 'close', true));
        bar.appendChild(btns);

        /* 空白处按下 = 拖拽窗口
           v4.1 DLL 直接支持 action:'drag'；旧 DLL 回退到易语言 win_drag 分支 */
        bar.addEventListener('mousedown', function (e) {
            if (e.button !== 0) return;
            if (e.target.closest && e.target.closest('.__sw_tb_btn__')) return;
            if (window.superview && typeof window.superview.drag === 'function') {
                window.superview.drag();
            } else if (window.yisinwv && window.yisinwv.api) {
                window.yisinwv.api('win_drag', {}, null);
            }
            e.preventDefault();
        });
        bar.addEventListener('dblclick', function (e) {
            if (e.target.closest && e.target.closest('.__sw_tb_btn__')) return;
            if (window.superview && window.superview.maximize) window.superview.maximize();
        });
        /* 标题栏区域不弹浏览器默认右键菜单 */
        bar.addEventListener('contextmenu', function (e) { e.preventDefault(); });

        document.body.appendChild(bar);

        var old = parseFloat(getComputedStyle(document.body).marginTop) || 0;
        document.body.style.marginTop = (old + cfg.height) + 'px';

        /* 运行时可改标题 / 图标 */
        window.TitleBar = {
            config: cfg,
            setTitle: function (t) { titleBox.textContent = t; },
            setIcon: function (url) {
                if (!img) {
                    img = document.createElement('img');
                    img.style.cssText = 'width:18px;height:18px;object-fit:contain;pointer-events:none;';
                    iconBox.appendChild(img);
                }
                img.src = url;
            }
        };
    }

    if (document.readyState === 'loading')
        document.addEventListener('DOMContentLoaded', init);
    else init();
})();
