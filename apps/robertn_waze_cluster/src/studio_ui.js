// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * studio_ui.js - Dark sapphire/carbon glass widescreen CID UI
 * rendered at 60fps via mgu-render/1 (layer mode over BMW ID7 app area 1812x638).
 *
 * Features:
 *   - 2-column widescreen Studio layout + live windshield HUD preview panel
 *   - Direct touch + drag sliders for all 7 G38 HUD background removal settings
 *   - Full iDrive rotary controller (knob / press / tilt) + touch support
 *   - Instant fallback to native BMW RHMI list when mgu-render is absent or toggled
 *
 * Strict Node 8.16.2 (ES2017): zero external dependencies.
 */
'use strict';

const { MguRenderClient } = require('./mgu_render.js');
const { GpuRecorder, GpuAtlasCache } = require('./gpu_recorder.js');
const fonts = require('./fonts.js');
const { t } = require('./i18n.js');
const {
    HUD_MAP_MODES, HUD_TRIGGERS, HUD_BG_MODES, HUD_SLIDERS, CARD_COLORS,
    SHOWN_ON, MAP_COLOURS, TURN_CARD_MODES
} = require('./waze_cluster_control.js');

const DEFAULT_W = 1812;
const DEFAULT_H = 638;
const RAIL_W = 336;
const PREVIEW_W = 456;
const CLOSED_RESHOW_MS = 650;

const C = {
    bgTop: '#050a12',
    bgBot: '#091220',
    railTop: '#070d18',
    railBot: '#050912',
    cardTop: '#101a2a',
    cardBot: '#0b121e',
    cardSelTop: '#5e1a1b',
    cardSelBot: '#240f15',
    cardHover: '#162338',
    border: '#1f324a',
    borderHi: '#345275',
    hairline: '#162538',
    red: '#ff4d45',
    redDark: '#992220',
    aqua: '#66e5fa',
    cyan: '#38bdf8',
    green: '#38d996',
    amber: '#f5b841',
    ink: '#f5f9ff',
    muted: '#94acc6',
    dim: '#5e7692',
    pillBg: '#0a121f',
    pillOnTop: '#1f5e88',
    pillOnBot: '#143e5c',
    trackBg: '#162436',
    windshieldTop: '#03070e',
    windshieldBot: '#091424',
};

const TABS = [
    { id: 'overview',     label: 'Overview & Display',    zh: '概览与投屏' },
    { id: 'cluster_card', label: 'Cluster Turn Card',     zh: '仪表转向卡片' },
    { id: 'hud_map',      label: 'HUD Map & Junction',    zh: 'HUD 地图与路口' },
    { id: 'hud_bg',       label: 'HUD Background Filter', zh: 'HUD 去背景微调' },
    { id: 'hud_card',     label: 'HUD Guidance Bar',      zh: 'HUD 导航指引条' },
    { id: 'system',       label: 'System & Logs',         zh: '系统与日志' },
];

function clamp(v, lo, hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

class StudioUi {
    constructor(opts) {
        opts = opts || {};
        this._control = opts.control;
        this._profiles = opts.profiles;
        this._builders = opts.someipBuilders || null;
        this._log = opts.log || { info() {}, warn() {} };
        this._onOpenLogs = opts.onOpenLogs || function () {};
        this._onClassic = opts.onClassic || function () {};
        this._onExit = opts.onExit || function () {};
        this._onShownChange = opts.onShownChange || function () {};
        this._isZh = opts.isZh || function () { return true; };

        this.w = DEFAULT_W;
        this.h = DEFAULT_H;
        this._appId = opts.appId || 'robertn_waze_cluster';
        const gpuLog = {
            info: (m) => { if (this._log && this._log.info) this._log.info(`studio_ui: ${m}`); },
            warn: (m) => { if (this._log && this._log.warn) this._log.warn(`studio_ui: ${m}`); },
            error: (m) => { if (this._log && this._log.error) this._log.error(`studio_ui: ${m}`); else if (this._log && this._log.warn) this._log.warn(`studio_ui: ${m}`); },
            debug: (m) => { if (this._log && this._log.debug) this._log.debug(`studio_ui: ${m}`); },
        };
        this.gpu = opts.gpu !== undefined ? opts.gpu : new MguRenderClient(this._appId, gpuLog, { mode: 'layer' });
        this._atlasCache = new GpuAtlasCache({ fonts });
        this._rec = new GpuRecorder(this.w, this.h, this._atlasCache);

        this.tab = 'overview';
        this.focusZone = 'rail';   // 'rail' (L1) | 'content' (L2) | 'sub' (L3 sub-item)
        this.railIdx = 0;
        this.focusIdx = 0;
        this.subIdx = 0;
        this.scrollY = 0;
        this.maxScroll = 0;
        this.editingSlider = null;
        this.editingDpad = null;
        this.classicOverride = false;

        this.hostVisible = false;
        this.shown = false;
        this.frontAllowed = true;
        this.closedByOutsideTouch = false;
        this._closedReshowTimer = null;
        this._showDelayTimer = null;
        this._keepaliveTimer = null;
        this._gpuReady = false;
        this._started = false;
        this._dirty = true;
        this._lastFrameMs = 0;
        this._lastDragMs = 0;
        this._hits = [];
        this._touch = null;
        this._ccuState = { knob: null, press: 0, tilt: '' };
        this._frontCcuWanted = false;
        this._frontCcuProxy = null;
        this._frontCcuStarted = false;

        this._bindGpu();
    }

    _tr(en, zh) {
        return this._isZh() ? zh : en;
    }

    _bindGpu() {
        const gpu = this.gpu;
        if (!gpu || !gpu.on) return;
        gpu.on('ready', (screen, info) => {
            if (!gpu.native || !info || !(info.touch || info.controller)) {
                this._gpuReady = false;
                return;
            }
            const sw = (screen && screen.w) || 1920;
            const sh = (screen && screen.h) || 720;
            const aa = (info && info.appArea && info.appArea.w > 0 && info.appArea.h > 0)
                ? info.appArea
                : { x: 108, y: 82, w: sw - 108, h: sh - 82 };
            const placeBox = {
                x: aa.x,
                y: aa.y,
                w: Math.max(aa.w, sw - aa.x),
                h: Math.max(aa.h, sh - aa.y),
            };
            this.w = placeBox.w;
            this.h = placeBox.h;
            this._rec.resize(this.w, this.h);
            this._atlasCache.reset();
            gpu.mode('layer');
            gpu.place({ x: placeBox.x, y: placeBox.y, w: placeBox.w, h: placeBox.h, scale: 1, ox: 0, oy: 0 });
            if (typeof gpu.fps === 'function') gpu.fps(60);
            gpu.claim([]);
            this._gpuReady = true;
            this._dirty = true;
            this._log.info(`studio_ui: mgu-render ready ${placeBox.w}x${placeBox.h} at ${placeBox.x},${placeBox.y} (touch=${!!info.touch}, controller=${!!info.controller}, frontGate=${!!info.frontGate})`);
            this._syncVisibility();
        });

        gpu.on('tick', () => {
            if (this.shown && this._dirty) this.flush();
        });

        gpu.on('state', (st) => {
            if (!st) return;
            this.frontAllowed = st.front !== false;
            if (!this.frontAllowed && this.shown) this._hideNow();
            else if (this.frontAllowed && this.hostVisible && !this.closedByOutsideTouch && !this.classicOverride) {
                this._syncVisibility();
            }
        });

        gpu.on('closed', () => {
            this.closedByOutsideTouch = true;
            this._hideNow();
            clearTimeout(this._closedReshowTimer);
            this._closedReshowTimer = setTimeout(() => {
                this._closedReshowTimer = null;
                this.closedByOutsideTouch = false;
                this._syncVisibility();
            }, CLOSED_RESHOW_MS);
            if (this._closedReshowTimer.unref) this._closedReshowTimer.unref();
        });

        gpu.on('close', () => {
            this._gpuReady = false;
            this._atlasCache.reset();
            this._hideNow();
        });

        gpu.on('touch', (phase, x, y) => {
            if (this.shown) {
                try { this._onTouch(phase, x, y); } catch (e) { this._log.warn(`studio_ui touch err: ${e && e.message}`); }
            }
        });

        gpu.on('ccu', (ev) => {
            if (this.shown) {
                try { this._onCcu(ev); } catch (e) { this._log.warn(`studio_ui ccu err: ${e && e.message}`); }
            }
        });

        gpu.on('error', (err) => {
            this._log.warn(`studio_ui gpu error: ${err && err.message || err}`);
        });

        gpu.on('renderer-error', (txt) => {
            this._log.warn(`studio_ui mgu-render error: ${txt}`);
        });
    }

    start() {
        if (this._started) return;
        this._started = true;
        try {
            const { installStockBmwFonts, warmupCjkAsync } = require('./bmw_font.js');
            installStockBmwFonts(fonts, { log: this._log });
            if (typeof warmupCjkAsync === 'function') {
                warmupCjkAsync(this._log, () => {
                    try {
                        if (this._atlasCache) this._atlasCache.reset();
                        if (this.gpu && this.gpu.sentAtlases) this.gpu.sentAtlases.clear();
                        this.requestRedraw();
                    } catch (e) { /* ignore */ }
                });
            }
        } catch (e) {
            this._log.warn(`studio_ui font init: ${e && e.message}`);
        }
        try {
            if (this.gpu && typeof this.gpu.connect === 'function') {
                this.gpu.connect();
            }
        } catch (e) {
            this._log.warn(`studio_ui gpu connect failed: ${e && e.message}`);
        }
    }

    stop() {
        this._hideNow();
        this._stopFrontCcuBridge();
        clearTimeout(this._closedReshowTimer);
        this._closedReshowTimer = null;
        clearTimeout(this._showDelayTimer);
        this._showDelayTimer = null;
        clearInterval(this._keepaliveTimer);
        this._keepaliveTimer = null;
        try {
            if (this.gpu && typeof this.gpu.close === 'function') this.gpu.close();
        } catch (e) { /* ignore */ }
        this._started = false;
    }

    setHostVisible(on) {
        on = !!on;
        if (on && this.hostVisible && this.shown && !this.classicOverride && !this.closedByOutsideTouch) {
            return;
        }
        this.hostVisible = on;
        clearTimeout(this._showDelayTimer);
        this._showDelayTimer = null;
        if (on) {
            this.classicOverride = false;
            this.closedByOutsideTouch = false;
            clearTimeout(this._closedReshowTimer);
            this._showDelayTimer = setTimeout(() => {
                this._showDelayTimer = null;
                this._syncVisibility();
            }, 220);
            if (this._showDelayTimer.unref) this._showDelayTimer.unref();
        } else {
            this._hideNow();
        }
    }

    requestRedraw() {
        this._dirty = true;
        if (this.shown) this.flush();
    }

    _syncVisibility() {
        if (!this.hostVisible || this.classicOverride || this.closedByOutsideTouch || !this.frontAllowed || !this._gpuReady) {
            this._hideNow();
            return;
        }
        const was = this.shown;
        this.shown = true;
        if (!was) {
            this.focusZone = 'rail';
            const ti = TABS.findIndex((x) => x.id === this.tab);
            this.railIdx = ti >= 0 ? ti : 0;
            this.subIdx = 0;
            this.editingSlider = null;
            this.editingDpad = null;
        }
        this._dirty = true;
        this.flush();
        if (this.shown && (!was || !this.gpu.visible)) {
            this.gpu.claim([{ x: 0, y: 0, w: this.w, h: this.h }]);
            this.gpu.show(true);
            const hasCtl = !!(this.gpu.info && this.gpu.info.controller);
            if (hasCtl) {
                this.gpu.grab(true);
            } else {
                this._startFrontCcuBridge();
            }
            this._startKeepalive();
            try { this._onShownChange(true, { controller: hasCtl }); } catch (e) { /* ignore */ }
        }
    }

    _startKeepalive() {
        if (this._keepaliveTimer) return;
        // Prevent mgu-render's 3s inactivity watchdog from hiding idle UI when X_GRAB is inactive.
        this._keepaliveTimer = setInterval(() => {
            if (!this.shown || !this.gpu || !this.gpu.ready || !this.gpu.native) return;
            if (!this.gpu.grabbing && typeof this.gpu.ackInput === 'function') {
                this.gpu.ackInput();
            }
        }, 1200);
        if (this._keepaliveTimer.unref) this._keepaliveTimer.unref();
    }

    _hideNow() {
        const was = this.shown;
        this.shown = false;
        this._dirty = false;
        this._touch = null;
        this.editingSlider = null;
        this.editingDpad = null;
        this._ccuState = { knob: null, press: 0, tilt: '' };
        this._frontCcuWanted = false;
        clearInterval(this._keepaliveTimer);
        this._keepaliveTimer = null;
        if (this._control && typeof this._control.flushPendingPersist === 'function') {
            this._control.flushPendingPersist();
        }
        if (this.gpu && typeof this.gpu.grab === 'function') {
            this.gpu.grab(false);
        }
        if (this.gpu && this.gpu.ready && this.gpu.native) {
            this.gpu.claim([]);
            this.gpu.show(false);
        }
        if (was) {
            try { this._onShownChange(false, { controller: !!(this.gpu && this.gpu.info && this.gpu.info.controller) }); } catch (e) { /* ignore */ }
        }
    }

    /* Direct BMW SOME/IP FrontCCU bridge: powers the iDrive rotary knob when
     * mgu-render reports info.controller === false (no mgu-inputgate.so in HMI). */
    _startFrontCcuBridge() {
        this._frontCcuWanted = true;
        if (this._frontCcuStarted || !this._builders || typeof this._builders.buildTypedProxy !== 'function') return;
        this._frontCcuStarted = true;
        Promise.resolve()
            .then(() => this._builders.buildTypedProxy('de.bmw.infotainment.controlelements.FrontCCU', '1'))
            .then((proxy) => {
                this._frontCcuProxy = proxy;
                return proxy.init().then(() => proxy);
            })
            .then((proxy) => proxy.waitUntilAvailable().then(() => proxy))
            .then((proxy) => {
                const attr = proxy && proxy.statusRotaryEncoderState;
                if (!attr || typeof attr.subscribe !== 'function') {
                    this._log.warn('studio_ui: FrontCCU.statusRotaryEncoderState unavailable');
                    return;
                }
                this._log.info('studio_ui: FrontCCU SOME/IP rotary bridge connected');
                return attr.subscribe((v) => {
                    if (!this.shown || !this._frontCcuWanted || !v) return;
                    try {
                        this._onCcu(this._decodeFrontCcu(v), false);
                    } catch (e) {
                        this._log.warn(`studio_ui FrontCCU err: ${e && e.message}`);
                    }
                });
            })
            .catch((err) => {
                this._frontCcuStarted = false;
                this._log.warn(`studio_ui FrontCCU bridge failed: ${err && err.message}`);
            });
    }

    _stopFrontCcuBridge() {
        this._frontCcuWanted = false;
        this._frontCcuProxy = null;
    }

    _decodeFrontCcu(v) {
        const enumStr = (x) => {
            if (x == null) return '';
            if (typeof x === 'string') return x.toUpperCase();
            if (typeof x === 'object') return String(x.name || x.value || '').toUpperCase();
            return '';
        };
        const knob = Number(v.frontRotaryEncoderOperation);
        const pbRaw = v.frontRotaryEncoderPushButton;
        const dfRaw = v.frontRotaryEncoderDeflection;
        const pbStr = enumStr(pbRaw);
        const dfStr = enumStr(dfRaw);
        let press = 0;
        if (pbRaw === 15 && dfRaw === 15) return { knob, press: 15, tilt: 15 };
        if (pbRaw === 1 || pbRaw === 2 || /^DREHGEBER_(KURZ|LANG)_GEDRUECKT$/.test(pbStr)) press = 1;
        let tilt = 0;
        if (dfRaw === 1 || dfRaw === 2 || /^NORD_(KURZ|LANG)_GEDRUECKT$/.test(dfStr)) tilt = 1;
        else if (dfRaw === 4 || dfRaw === 5 || /^OST_(KURZ|LANG)_GEDRUECKT$/.test(dfStr)) tilt = 4;
        else if (dfRaw === 7 || dfRaw === 8 || /^SUED_(KURZ|LANG)_GEDRUECKT$/.test(dfStr)) tilt = 7;
        else if (dfRaw === 10 || dfRaw === 11 || /^WEST_(KURZ|LANG)_GEDRUECKT$/.test(dfStr)) tilt = 10;
        return { knob: Number.isFinite(knob) ? knob : undefined, press, tilt };
    }

    /* Build interactive rows for the active tab. */
    _buildItems() {
        const c = this._control;
        const prof = this._profiles;
        const cfgOk = c.canChangeHudConfig();
        const hudSizeOk = c.canChangeHudSize();
        const bgOn = cfgOk && c.hudBgMode() !== 'off';

        if (this.tab === 'overview') {
            const items = [
                {
                    id: 'show_on', type: 'pills',
                    label: this._tr('Display Target', '投屏显示位置'),
                    sub: this._tr('Nav HUD: HUD only when navigating; Cluster+Nav: cluster always, HUD when navigating', '仅导航HUD：平时不显示，导航时仅投HUD；仪表+导航HUD：平时投仪表，导航双屏'),
                    enabled: c.canChooseShownOn(),
                    value: c.shownOn(),
                    options: [
                        { v: 'cluster', l: this._tr('Cluster', '仅仪表') },
                        { v: 'hud', l: this._tr('Nav HUD', '仅导航HUD') },
                        { v: 'hud_nav', l: this._tr('Cluster+Nav', '仪表+导航HUD') },
                        { v: 'both', l: this._tr('Both', '仪表+HUD') },
                        { v: 'off', l: this._tr('Off', '关闭') },
                    ],
                    onSet: (v) => c.showOn(v),
                },
                {
                    id: 'profile_own', type: 'toggle',
                    label: this._tr('Own Settings for Driver', '此驾驶员专属设置'),
                    sub: this._tr('Save display & HUD settings per BMW driver profile', '为当前宝马账号独立保存仪表与 HUD 参数'),
                    enabled: prof ? prof.canChooseOwn() : false,
                    value: prof ? prof.ownShown() : false,
                    onToggle: () => { if (prof) prof.setOwn(!prof.own); },
                },
                {
                    id: 'cp_colours', type: 'pills',
                    label: this._tr('CarPlay Map Colours', 'CarPlay 地图配色'),
                    sub: this._tr('Independent day/night map theme for cluster & HUD', '独立控制仪表与 HUD 的 CarPlay 地图日夜配色'),
                    enabled: c.canSetCarplayView(),
                    value: c.mapColours(),
                    options: [
                        { v: 'auto', l: this._tr('Auto', '自动') },
                        { v: 'day', l: this._tr('Light', '浅色') },
                        { v: 'night', l: this._tr('Dark', '深色') },
                    ],
                    onSet: (v) => c.setMapColours(v),
                },
                {
                    id: 'hide_guide', type: 'toggle',
                    label: this._tr("Hide BMW's Turn Box", '隐藏 BMW 原厂转向框'),
                    sub: this._tr('Avoid duplicate guidance prompts over cluster map', '显示手机地图时隐藏原车重复转向提示'),
                    enabled: c.hideGuidance() !== null && !c.guidanceUnavailable() && c.clusterOn() !== false,
                    value: !!c.hideGuidance() && !c.guidanceUnavailable(),
                    onToggle: () => c.toggleGuidance(),
                },
            ];
            return items;
        }

        if (this.tab === 'cluster_card') {
            const ccOk = c.canChangeClusterCardConfig();
            const tcSize = c.turnCardSize();
            const tcSizeStep = c.turnCardSizeStep();
            const tcAlpha = c.turnCardAlpha();
            const tcAlphaStep = c.turnCardAlphaStep();
            return [
                {
                    id: 'turn_card', type: 'pills',
                    label: this._tr('Cluster Turn Card', '仪表转向卡片模式'),
                    sub: this._tr('Shows arrow, road, ETA & remaining trip time on cluster', '在仪表地图上显示转向箭头、路名、到达与剩余时间'),
                    enabled: c.canSetTurnCard(),
                    value: c.turnCard(),
                    options: [
                        { v: 'off', l: this._tr('Off', '关闭') },
                        { v: 'bottom', l: this._tr('Bottom', '下方') },
                        { v: 'top', l: this._tr('Top', '顶部') },
                    ].concat(c.hasPhoneCard() ? [{ v: 'phone', l: this._tr('Phone', '手机自带') }] : []),
                    onSet: (v) => c.setTurnCard(v),
                },
                {
                    id: 'turn_card_size', type: 'slider',
                    label: this._tr('Card Size', '仪表卡片大小'),
                    sub: this._tr('Scale cluster turn card (75%–150%)', '调节仪表转向卡片缩放比例（75%–150%）'),
                    enabled: c.canSetTurnCardSize(),
                    step: tcSizeStep == null ? 5 : tcSizeStep,
                    maxSteps: 15,
                    display: tcSize == null ? '—' : `${tcSize}%`,
                    onStep: (st) => c.setTurnCardSizeStep(st),
                },
                {
                    id: 'turn_card_alpha', type: 'slider',
                    label: this._tr('Card Plate Opacity', '仪表卡片底板透明度'),
                    sub: this._tr('0% pure transparent floating text · 100% solid dark plate', '0% 纯透明悬浮无底板 · 100% 不透明深色底板'),
                    enabled: ccOk,
                    step: tcAlphaStep == null ? 16 : tcAlphaStep,
                    maxSteps: 20,
                    display: tcAlpha == null ? '—' : `${tcAlpha}%`,
                    onStep: (st, opts) => c.setTurnCardAlphaStep(st, opts),
                },
                {
                    id: 'turn_card_arrow_col', type: 'pills',
                    label: this._tr('Turn Arrow Colour', '仪表卡片箭头颜色'),
                    sub: this._tr('Choose cluster turn card arrow highlight colour', '自定义仪表转向卡片指引箭头颜色'),
                    enabled: ccOk,
                    value: c.turnCardArrowColor() == null ? 0 : c.turnCardArrowColor(),
                    options: CARD_COLORS.map((x) => ({ v: x.id, l: this._tr(x.en, x.zh), swatch: x.hex })),
                    onSet: (v) => c.setTurnCardArrowColor(v),
                },
                {
                    id: 'turn_card_text_col', type: 'pills',
                    label: this._tr('Card Text Colour', '仪表卡片文字颜色'),
                    sub: this._tr('Choose cluster turn card distance, road & ETA colour', '自定义仪表转向卡片距离、路名与剩余时间文字颜色'),
                    enabled: ccOk,
                    value: c.turnCardTextColor() == null ? 0 : c.turnCardTextColor(),
                    options: CARD_COLORS.map((x) => ({ v: x.id, l: this._tr(x.en, x.zh), swatch: x.hex })),
                    onSet: (v) => c.setTurnCardTextColor(v),
                },
                {
                    id: 'turn_card_top_pos', type: 'dpad',
                    label: this._tr('Top Card Position', '上方位置微调（上下左右）'),
                    sub: c.turnCardTopPositionText(),
                    enabled: ccOk,
                    onDir: (dir) => dir === 'centre' ? c.centreTurnCardTop() : c.moveTurnCardTop(dir),
                },
                {
                    id: 'turn_card_bot_pos', type: 'dpad',
                    label: this._tr('Bottom Card Position', '下方位置微调（上下左右）'),
                    sub: c.turnCardBotPositionText(),
                    enabled: ccOk,
                    onDir: (dir) => dir === 'centre' ? c.centreTurnCardBot() : c.moveTurnCardBot(dir),
                },
                {
                    id: 'turn_card_example', type: 'action',
                    label: this._tr('Preview Cluster Card (10 s)', '显示仪表示例卡片（10 秒）'),
                    sub: this._tr('Show sample arrow, road, ETA & remaining time on cluster', '原地预览仪表卡片样式、透明度、大小与剩余时间'),
                    enabled: c.canShowTurnCardExample(),
                    btnLabel: this._tr('Preview', '原地预览'),
                    onClick: () => c.showTurnCardExample(false),
                },
            ];
        }

        if (this.tab === 'hud_map') {
            const sizePct = c.hudWidthPct ? c.hudWidthPct() : null;
            const sizeStep = c.hudSizeStep();
            return [
                {
                    id: 'hud_map_mode', type: 'pills',
                    label: this._tr('HUD Map Mode', 'HUD 地图模式'),
                    sub: this._tr('Always-on map, smart junction popup, or guidance bar only', '选择全屏常驻、接近路口自动弹出大地图，或仅显示指引条'),
                    enabled: cfgOk,
                    value: c.hudMapMode(),
                    options: [
                        { v: 'always', l: this._tr('Always On', '全屏常驻') },
                        { v: 'junction', l: this._tr('Junction Popup', '路口弹出') },
                        { v: 'card_only', l: this._tr('Bar Only', '仅指引条') },
                    ],
                    onSet: (v) => c.setHudMapMode(v),
                },
                {
                    id: 'hud_trigger_m', type: 'pills',
                    label: this._tr('Junction Popup Distance', '路口弹出距离'),
                    sub: this._tr('Auto-show large HUD map within this distance of a turn', '平时仅显箭头路名，进入此距离自动弹出大地图'),
                    enabled: cfgOk && c.hudMapMode() === 'junction',
                    value: c.hudTriggerM(),
                    options: HUD_TRIGGERS.map((m) => ({ v: m, l: `${m}m` })),
                    onSet: (v) => c.setHudTriggerM(v),
                },
                {
                    id: 'hud_size', type: 'slider',
                    label: this._tr('HUD Map Width', 'HUD 地图大小'),
                    sub: this._tr('Resize HUD map width (30%–85%)', '调节前挡 HUD 地图显示宽度（30%–85%）'),
                    enabled: hudSizeOk,
                    step: sizeStep == null ? 0 : sizeStep,
                    maxSteps: 11,
                    display: c.hudSizeText().replace(/^[^:：]+[:：]\s*/, ''),
                    onStep: (st, opts) => c.setHudSizeStep(st, opts),
                },
                {
                    id: 'hud_pos', type: 'dpad',
                    label: this._tr('HUD Map Position', 'HUD 地图位置'),
                    sub: c.hudPositionText(),
                    enabled: hudSizeOk,
                    onDir: (dir) => dir === 'centre' ? c.centreHud() : c.moveHud(dir),
                },
                {
                    id: 'hud_ceil_y', type: 'slider',
                    label: this._tr('HUD Map Upper Limit', 'HUD 地图上限保留高度'),
                    sub: this._tr('Reserve top space for map only; guidance bar & other overlays unrestricted', '仅限制 HUD 地图上移与放大上沿，导航指引条等其他显示不受影响'),
                    enabled: cfgOk,
                    step: c.hudSliderStep('hud_ceil_y') == null ? 8 : c.hudSliderStep('hud_ceil_y'),
                    maxSteps: 24,
                    display: c.hudSliderValue('hud_ceil_y') == null ? '—' : (c.hudSliderValue('hud_ceil_y') === 0 ? this._tr('Off', '不限制') : `${c.hudSliderValue('hud_ceil_y')} px`),
                    onStep: (st, opts) => c.setHudSliderStep('hud_ceil_y', st, opts),
                },
                {
                    id: 'hud_floor_y', type: 'slider',
                    label: this._tr('HUD Map Lower Reserve', 'HUD 地图下方保留高度'),
                    sub: this._tr('Reserve space below map for vector lane arrows; map never overlaps it', '在地图下方预留专属高度安放车道指引箭头，地图下移与放大不侵入'),
                    enabled: cfgOk,
                    step: c.hudSliderStep('hud_floor_y') == null ? 9 : c.hudSliderStep('hud_floor_y'),
                    maxSteps: 20,
                    display: c.hudSliderValue('hud_floor_y') == null ? '—' : (c.hudSliderValue('hud_floor_y') === 0 ? this._tr('Off', '不限制') : `${c.hudSliderValue('hud_floor_y')} px`),
                    onStep: (st, opts) => c.setHudSliderStep('hud_floor_y', st, opts),
                },
                {
                    id: 'hud_zoom', type: 'toggle',
                    label: this._tr('Junction Zoom Crop', 'HUD 路口放大裁切'),
                    sub: this._tr('Enlarge road ahead around your car for clearer turns', '居中放大自车前方视野，分叉口更醒目'),
                    enabled: cfgOk,
                    value: c.hudZoom() === true,
                    onToggle: () => c.toggleHudZoom(),
                },
                {
                    id: 'hud_zoom_pct', type: 'slider',
                    label: this._tr('Junction Zoom Ratio', '路口放大裁切比例'),
                    sub: this._tr('Adjust zoom crop magnification (110%–220%, higher = tighter)', '自选裁切放大倍率（110%–220%，越大越聚焦前方路口）'),
                    enabled: cfgOk && c.hudZoom() === true,
                    step: c.hudSliderStep('hud_zoom_pct') == null ? 4 : c.hudSliderStep('hud_zoom_pct'),
                    maxSteps: 11,
                    display: c.hudSliderValue('hud_zoom_pct') == null ? '—' : `${c.hudSliderValue('hud_zoom_pct')}% (${(c.hudSliderValue('hud_zoom_pct') / 100).toFixed(1)}x)`,
                    onStep: (st, opts) => c.setHudSliderStep('hud_zoom_pct', st, opts),
                },
                {
                    id: 'hud_fps', type: 'pills',
                    label: this._tr('HUD Map Frame Rate', 'HUD 地图帧率'),
                    sub: this._tr('10-15 fps best for dual screens; 20-30 fps best for HUD-only', '双屏同开建议 10-15 帧；仅开 HUD 可选 20-30 帧'),
                    enabled: cfgOk,
                    value: c.hudFps() == null ? 10 : c.hudFps(),
                    options: [
                        { v: 10, l: this._tr('10 fps', '10 帧(默认)') },
                        { v: 15, l: this._tr('15 fps', '15 帧(流畅)') },
                        { v: 20, l: this._tr('20 fps', '20 帧(高刷)') },
                        { v: 30, l: this._tr('30 fps', '30 帧(极限)') },
                    ],
                    onSet: (v) => c.setHudFps(v),
                },
                {
                    id: 'hud_keep', type: 'toggle',
                    label: this._tr("Keep Over BMW Pop-ups", '保持在原厂弹窗之上'),
                    sub: this._tr('Keep HUD map visible during stock lists & pop-ups', '关闭时遇来电或原车弹窗自动让位'),
                    enabled: c.canKeepHud(),
                    value: c.hudKeepShown() === true,
                    onToggle: () => c.toggleHudKeep(),
                },
            ];
        }

        if (this.tab === 'hud_bg') {
            const sliderDefs = [
                ['hud_bg_fade',   'Background Removal',       '去背景强度',       '100% makes map background pure transparent black (Y=0)', '100% 时背景完全转为真黑（Y=0）透明', '%'],
                ['hud_bg_top',    'Top Translucent Feather',  '上边半透明羽化',   'Smoothly fade the top map edge into the windshield',      '地图上边半透明渐隐羽化，自然融入前方远景', ' px'],
                ['hud_bg_bottom', 'Bottom Translucent Feather','下边半透明羽化',  'Smoothly fade the bottom map edge above speed & lanes',   '地图下边独立半透明渐隐羽化，柔和过渡至底部保留区', ' px'],
                ['hud_bg_left',   'Left Translucent Feather', '左边半透明羽化',   'Smoothly fade the left edge away from the 5AU area',      '地图左边独立半透明渐隐羽化，柔和避让 5AU 区域', ' px'],
                ['hud_bg_right',  'Right Translucent Feather','右边半透明羽化',   'Smoothly fade the right map edge into the glass',         '地图右边独立半透明渐隐羽化，消除右侧硬切边', ' px'],
                ['hud_bg_cut',    'Bright-Line Threshold',    '亮线阈值',         'Lower keeps more thin roads; higher rejects bright roofs', '调低保留细路，调高过滤亮色建筑与地面', ''],
                ['hud_bg_detail', 'Lane & Zebra Detail',      '车道/斑马线细节',  'Boost narrow lane markings, arrows and crosswalks',        '增强车道线、引导箭头与斑马线清晰度', '%'],
                ['hud_bg_green',  'Green Route Retention',    '绿线保留强度',     'Keep vivid green route while removing grass & parks',      '保留绿色导航线，同时过滤绿地公园', '%'],
                ['hud_bg_warm',   'Traffic & Signal Keep',    '红橙路况与红绿灯', 'Keep traffic bars & boost red/green/yellow traffic lights', '保留红橙黄拥堵路况并增强红绿灯清晰度', '%'],
                ['hud_bg_gain',   'HUD Brightness Gain',      'HUD 亮度增益',     'Boost or soften filtered road brightness on glass',        '整体提升或柔化去背后的路线亮度', '%'],
            ];
            const items = [
                {
                    id: 'hud_bg_mode', type: 'pills',
                    label: this._tr('HUD Background Removal', 'HUD 日夜去背景模式'),
                    sub: this._tr('True-black (Y=0) day/night sky, building & park removal', '全范围真黑透明化，自动去除白天蓝天/建筑/绿地与夜间灰底'),
                    enabled: cfgOk,
                    value: c.hudBgMode(),
                    options: [
                        { v: 'off', l: this._tr('Off', '关闭') },
                        { v: 'auto', l: this._tr('Auto Day/Night', '自动日夜') },
                        { v: 'custom', l: this._tr('Custom', '自定义') },
                    ],
                    onSet: (v) => c.setHudBgMode(v),
                },
                {
                    id: 'hud_crop_left', type: 'slider',
                    label: this._tr('Left Crop (5AU Clear)', '左侧裁切避让5AU'),
                    sub: this._tr('Trim left oncoming lanes while keeping own lanes & 5AU clear', '从左侧裁掉对向车道，仅留本方行驶车道并避开左侧 5AU 区域'),
                    enabled: cfgOk,
                    step: c.hudSliderStep('hud_crop_left') == null ? 8 : c.hudSliderStep('hud_crop_left'),
                    maxSteps: 15,
                    display: c.hudSliderValue('hud_crop_left') == null ? '—' : (c.hudSliderValue('hud_crop_left') === 0 ? this._tr('Off', '不裁切') : `${c.hudSliderValue('hud_crop_left')}%`),
                    onStep: (st, opts) => c.setHudSliderStep('hud_crop_left', st, opts),
                },
                {
                    id: 'hud_crop_right', type: 'slider',
                    label: this._tr('Right Edge Crop', '右侧裁切'),
                    sub: this._tr('Trim right-side tunnel wall / map clutter without stretching lanes', '从右侧裁切多余地图或隧道壁区域，不拉伸本方车道'),
                    enabled: cfgOk,
                    step: c.hudSliderStep('hud_crop_right') == null ? 0 : c.hudSliderStep('hud_crop_right'),
                    maxSteps: 15,
                    display: c.hudSliderValue('hud_crop_right') == null ? '—' : (c.hudSliderValue('hud_crop_right') === 0 ? this._tr('Off', '不裁切') : `${c.hudSliderValue('hud_crop_right')}%`),
                    onStep: (st, opts) => c.setHudSliderStep('hud_crop_right', st, opts),
                },
            ];
            sliderDefs.forEach(([key, en, zh, subEn, subZh, unit]) => {
                const spec = HUD_SLIDERS[key];
                const val = c.hudSliderValue(key);
                const step = c.hudSliderStep(key);
                items.push({
                    id: key, type: 'slider',
                    label: this._tr(en, zh),
                    sub: this._tr(subEn, subZh),
                    enabled: bgOn,
                    step: step == null ? 0 : step,
                    maxSteps: Math.round((spec.max - spec.min) / spec.step),
                    display: val == null ? '—' : `${val}${unit}`,
                    onStep: (st, opts) => c.setHudSliderStep(key, st, opts),
                });
            });
            items.push({
                id: 'hud_reset', type: 'action',
                label: this._tr('Reset HUD Defaults', '恢复 HUD 默认参数'),
                sub: this._tr('Restore G38 recommended day/night filter & card defaults', '一键还原 G38 推荐的去背景与指引条参数'),
                enabled: cfgOk,
                btnLabel: this._tr('Reset', '一键恢复'),
                onClick: () => c.resetHudDefaults(),
            });
            return items;
        }

        if (this.tab === 'hud_card') {
            const asz = c.hudSliderValue('hud_arrow_size');
            const aszStep = c.hudSliderStep('hud_arrow_size');
            const rsz = c.hudSliderValue('hud_road_size');
            const rszStep = c.hudSliderStep('hud_road_size');
            const esz = c.hudSliderValue('hud_eta_size');
            const eszStep = c.hudSliderStep('hud_eta_size');
            const lsz = c.hudSliderValue('hud_speed_arrow_size');
            const lszStep = c.hudSliderStep('hud_speed_arrow_size');
            const cardOn = c.hudCard() === true;
            const showArrow = cardOn && c.hudShowArrow() !== false;
            const showRoad = cardOn && c.hudShowRoad() !== false;
            const showEta = cardOn && c.hudShowEta() !== false;
            const showLanes = cardOn && c.hudShowLanes() !== false;
            const swapVal = c.hudCardSwap() === true ? 'swapped' : 'normal';
            return [
                {
                    id: 'hud_card_preset', type: 'pills',
                    label: this._tr('Guidance Bar Preset', '指引条显示预设'),
                    sub: this._tr('Full custom bar, OEM arrow complement (ETA only), or Off', '完整自绘、原厂箭头互补（仅补剩余时间）或关闭'),
                    enabled: cfgOk,
                    value: c.hudCardPreset(),
                    options: [
                        { v: 'full',     l: this._tr('Full', '完整自绘') },
                        { v: 'oem_plus', l: this._tr('OEM+ETA', '原厂互补') },
                        { v: 'road_eta', l: this._tr('Road+ETA', '路名+时间') },
                        { v: 'off',      l: this._tr('Off', '关闭') },
                    ],
                    onSet: (v) => c.setHudCardPreset(v),
                },
                {
                    id: 'hud_show_arrow', type: 'toggle',
                    label: this._tr('Show Turn Arrow', '显示自绘转向箭头'),
                    sub: this._tr('Turn off to keep stock BMW HUD arrow without overlap', '关闭后可配合宝马原厂 HUD 箭头使用，避免双箭头重叠'),
                    enabled: cfgOk,
                    value: showArrow,
                    onToggle: () => c.toggleHudShowArrow(),
                },
                {
                    id: 'hud_show_road', type: 'toggle',
                    label: this._tr('Show Distance & Road', '显示路口距离与路名'),
                    sub: this._tr('Show next-turn distance and street name on HUD', '在前挡显示下一路口距离与中文路名'),
                    enabled: cfgOk,
                    value: showRoad,
                    onToggle: () => c.toggleHudShowRoad(),
                },
                {
                    id: 'hud_show_lanes', type: 'toggle',
                    label: this._tr('Show Lane Guidance Arrows', '显示路面车道指引箭头'),
                    sub: this._tr('Vector lane arrows with cyan underline bar; one-tap top-left or bottom-right', '矢量推荐车道箭头+青色下划线，支持一键切左上角或右下角'),
                    enabled: cfgOk,
                    value: showLanes,
                    onToggle: () => c.toggleHudShowLanes(),
                },
                {
                    id: 'hud_lanes_anchor', type: 'pills',
                    label: this._tr('Lane Arrows Quick Position', '路面箭头一键切换位置'),
                    sub: this._tr('Top-Left = under main turn arrow · Bottom-Right = below HUD map (clear of speed)', '左上角=主引导箭头正下方 · 右下角=地图下方避让时速'),
                    enabled: cfgOk && showLanes,
                    value: c.hudLanesAnchor() || 'bottom_right',
                    options: [
                        { v: 'top_left',     l: this._tr('Top-Left', '左上角') },
                        { v: 'bottom_right', l: this._tr('Bottom-Right', '右下角') },
                    ],
                    onSet: (v) => c.setHudLanesAnchor(v),
                },
                {
                    id: 'hud_lanes_style', type: 'pills',
                    label: this._tr('Lane Arrows Style', '车道箭头显示样式'),
                    sub: this._tr('Amap Raw = 100% accurate native Amap arrows & variable lanes (recommended) · Vector = redrawn arrows', '高德原图100%还原高德箭头与可变车道（推荐）· 矢量重绘为简化箭头'),
                    enabled: cfgOk && showLanes,
                    value: c.hudLanesStyle() || 'raw',
                    options: [
                        { v: 'raw',    l: this._tr('Amap Raw', '高德原图') },
                        { v: 'vector', l: this._tr('Vector', '矢量重绘') },
                    ],
                    onSet: (v) => c.setHudLanesStyle(v),
                },
                {
                    id: 'hud_lanes_size', type: 'slider',
                    label: this._tr('Lane Arrows Size', '路面车道箭头大小'),
                    sub: this._tr('Scale lane guidance arrows independently (60%–160%)', '独立调节路面车道指引箭头缩放大小（60%–160%）'),
                    enabled: cfgOk && showLanes,
                    step: lszStep == null ? 8 : lszStep,
                    maxSteps: 20,
                    display: lsz == null ? '—' : `${lsz}%`,
                    onStep: (st, opts) => c.setHudSliderStep('hud_speed_arrow_size', st, opts),
                },
                {
                    id: 'hud_lanes_pos', type: 'dpad',
                    label: this._tr('Lane Arrows Fine Position', '路面车道箭头位置微调'),
                    sub: c.hudLanesPositionText(),
                    enabled: cfgOk && showLanes,
                    onDir: (dir) => dir === 'centre' ? c.centreHudLanes() : c.moveHudLanes(dir),
                },
                {
                    id: 'hud_show_eta', type: 'toggle',
                    label: this._tr('Show Remaining Time & ETA', '显示剩余时间与到达时间'),
                    sub: this._tr('Show arrival time, remaining trip distance and time', '在前挡补充显示预计到达时间、剩余里程与剩余时间'),
                    enabled: cfgOk,
                    value: showEta,
                    onToggle: () => c.toggleHudShowEta(),
                },
                {
                    id: 'hud_card_plate', type: 'toggle',
                    label: this._tr('Dark Glass Plate', '指引条深色半透明底板'),
                    sub: this._tr('Off = pure transparent floating text; On = dark glass card', '关闭为纯悬浮无边框效果；开启则增加深色衬底'),
                    enabled: cfgOk && cardOn,
                    value: c.hudCardPlate() === true,
                    onToggle: () => c.toggleHudCardPlate(),
                },
                {
                    id: 'hud_arrow_col', type: 'pills',
                    label: this._tr('HUD Arrow Colour', 'HUD 指引箭头颜色'),
                    sub: this._tr('Choose windshield HUD turn arrow colour', '自定义前挡 HUD 转向指引箭头颜色'),
                    enabled: cfgOk && showArrow,
                    value: c.hudArrowColor() == null ? 0 : c.hudArrowColor(),
                    options: CARD_COLORS.map((x) => ({ v: x.id, l: this._tr(x.en, x.zh), swatch: x.hex })),
                    onSet: (v) => c.setHudArrowColor(v),
                },
                {
                    id: 'hud_text_col', type: 'pills',
                    label: this._tr('HUD Text Colour', 'HUD 指引文字颜色'),
                    sub: this._tr('Choose windshield HUD distance, road & ETA text colour', '自定义前挡 HUD 距离、路名与剩余时间文字颜色'),
                    enabled: cfgOk && (showRoad || showEta),
                    value: c.hudTextColor() == null ? 0 : c.hudTextColor(),
                    options: CARD_COLORS.map((x) => ({ v: x.id, l: this._tr(x.en, x.zh), swatch: x.hex })),
                    onSet: (v) => c.setHudTextColor(v),
                },
                {
                    id: 'hud_card_swap', type: 'pills',
                    label: this._tr('Swap Arrow & ETA Sides', '箭头路名与剩余时间互换'),
                    sub: this._tr('Swap left/right order of maneuver road and remaining time', '一键互换箭头路名与到达/剩余时间的左右显示位置'),
                    enabled: cfgOk && cardOn,
                    value: swapVal,
                    options: [
                        { v: 'normal',  l: this._tr('Arrow | ETA', '左箭头 · 右剩余') },
                        { v: 'swapped', l: this._tr('ETA | Arrow', '左剩余 · 右箭头') },
                    ],
                    onSet: (v) => {
                        const want = v === 'swapped';
                        if ((c.hudCardSwap() === true) !== want) c.toggleHudCardSwap();
                    },
                },
                {
                    id: 'hud_card_pos', type: 'dpad',
                    label: this._tr('Guidance Bar Position', '指引条整体位置微调'),
                    sub: c.hudCardPositionText(),
                    enabled: cfgOk && cardOn,
                    onDir: (dir) => dir === 'centre' ? c.centreHudCard() : c.moveHudCard(dir),
                },
                {
                    id: 'hud_arrow_size', type: 'slider',
                    label: this._tr('Turn Arrow Size', '转向箭头大小'),
                    sub: this._tr('Scale turn arrow independently in place (75%–200%)', '独立放大或缩小转向箭头（75%–200%），原地居中不挤偏'),
                    enabled: cfgOk && showArrow,
                    step: aszStep == null ? 8 : aszStep,
                    maxSteps: 25,
                    display: asz == null ? '—' : `${asz}%`,
                    onStep: (st, opts) => c.setHudSliderStep('hud_arrow_size', st, opts),
                },
                {
                    id: 'hud_arrow_pos', type: 'dpad',
                    label: this._tr('Turn Arrow Position', '转向箭头位置微调'),
                    sub: c.hudArrowPositionText(),
                    enabled: cfgOk && showArrow,
                    onDir: (dir) => dir === 'centre' ? c.centreHudArrow() : c.moveHudArrow(dir),
                },
                {
                    id: 'hud_road_size', type: 'slider',
                    label: this._tr('Distance & Road Size', '距离与路名大小'),
                    sub: this._tr('Scale distance & street name independently (75%–150%)', '独立调节下一路口距离与路名字号（75%–150%）'),
                    enabled: cfgOk && showRoad,
                    step: rszStep == null ? 5 : rszStep,
                    maxSteps: 15,
                    display: rsz == null ? '—' : `${rsz}%`,
                    onStep: (st, opts) => c.setHudSliderStep('hud_road_size', st, opts),
                },
                {
                    id: 'hud_road_pos', type: 'dpad',
                    label: this._tr('Distance & Road Position', '距离与路名位置微调'),
                    sub: c.hudRoadPositionText(),
                    enabled: cfgOk && showRoad,
                    onDir: (dir) => dir === 'centre' ? c.centreHudRoad() : c.moveHudRoad(dir),
                },
                {
                    id: 'hud_eta_size', type: 'slider',
                    label: this._tr('Remaining Time Size', '剩余时间大小'),
                    sub: this._tr('Scale arrival & remaining time independently (75%–150%)', '独立调节到达与剩余时间/里程字号（75%–150%）'),
                    enabled: cfgOk && showEta,
                    step: eszStep == null ? 5 : eszStep,
                    maxSteps: 15,
                    display: esz == null ? '—' : `${esz}%`,
                    onStep: (st, opts) => c.setHudSliderStep('hud_eta_size', st, opts),
                },
                {
                    id: 'hud_eta_pos', type: 'dpad',
                    label: this._tr('Remaining Time Position', '剩余时间位置微调'),
                    sub: c.hudEtaPositionText(),
                    enabled: cfgOk && showEta,
                    onDir: (dir) => dir === 'centre' ? c.centreHudEta() : c.moveHudEta(dir),
                },
            ];
        }

        // system tab
        return [
            {
                id: 'cp_patch', type: 'action2',
                label: 'CarPlay',
                sub: c.statusText(),
                enabled1: c.canEnable(), btn1: this._tr('Patch', '应用补丁'), on1: () => c.enableMap(),
                enabled2: c.canDisable(), btn2: this._tr('Remove', '移除补丁'), on2: () => c.disableMap(),
            },
            {
                id: 'aa_patch', type: 'action2',
                label: 'Android Auto',
                sub: c.aaStatusText(),
                enabled1: c.canEnableAa(), btn1: this._tr('Patch', '应用补丁'), on1: () => c.enableAa(),
                enabled2: c.canDisableAa(), btn2: this._tr('Remove', '移除补丁'), on2: () => c.disableAa(),
            },
            {
                id: 'restart', type: 'action',
                label: this._tr('Restart Head Unit', '重启 iDrive 主机'),
                sub: c.restartText() || this._tr('Required only when applying or removing patches', '仅在应用/移除补丁后需要重启一次生效'),
                enabled: c.canRestart(),
                btnLabel: this._tr('Restart', '立即重启'),
                danger: true,
                onClick: () => c.requestRestart(),
            },
            {
                id: 'apply_preset', type: 'action',
                label: this._tr('Apply Tuned G38 Preset', '一键应用预设参数'),
                sub: this._tr('Apply baked simulator layout (65% +230px · 20fps · custom filter · bottom-right ETA)', '升级覆盖旧配置时点此恢复模拟器调校参数（65% 右移230 · 20帧 · 去背165 · ETA右下底）'),
                enabled: cfgOk,
                btnLabel: this._tr('Apply Preset', '应用预设'),
                onClick: () => c.applyPresetDefaults(),
            },
            {
                id: 'logs', type: 'action',
                label: this._tr('Diagnostic Logs & QR', '诊断日志与扫码下载'),
                sub: (this.gpu && this.gpu.info && this.gpu.info.controller)
                    ? this._tr('Rotary: hardware grab active (mgu-inputgate) · Open Logs & QR', '旋钮模式：硬件直管已生效（防左拨退出）· 打开日志扫码')
                    : this._tr('Rotary: passive (install mgu-inputgate & reboot to lock knob)', '旋钮模式：旁听（需装 mgu-inputgate 并重启车机防退出）'),
                enabled: true,
                btnLabel: this._tr('Open Logs', '打开日志'),
                onClick: () => {
                    this.classicOverride = true;
                    this._hideNow();
                    this._onOpenLogs();
                },
            },
        ];
    }

    /* Render the dark glass Studio UI onto any Canvas/GpuRecorder surface. */
    renderTo(cv) {
        const W = this.w, H = this.h;
        this._hits = [];
        const addHit = (x, y, w, h, fn, sliderMeta) => {
            this._hits.push({ x, y, w, h, fn, slider: sliderMeta || null });
        };
        /* canvas.js / gpu_recorder.js take baseline Y: convert top-box Y cleanly. */
        const txt = (str, x, topY, size, col, opt) => {
            cv.text(str, x, topY + Math.round(size * 0.82), size, col, opt);
        };

        // 1. Deep sapphire-obsidian background gradient + subtle M-ambient top bar
        cv.fillGradV(0, 0, W, H, C.bgTop, C.bgBot);
        cv.fillGradH(0, 0, W, 3, '#1f6feb', '#ff4d45');

        // 2. Left Navigation Rail
        cv.fillGradV(0, 3, RAIL_W, H - 3, C.railTop, C.railBot);
        cv.fillRect(RAIL_W, 0, 1, H, C.border);

        // Brand header + live connection badge
        txt(this._tr('iDrive-Apps HUD Mod', '基于iDrive-Apps开源版修改'), 18, 16, 20, C.ink, { font: 'bold' });
        txt('小白学摄影：370276346', 18, 43, 15, C.aqua, { font: 'label' });
        txt('版本 v0.12.61 · woc 0.22.50', 18, 64, 14, C.muted, { font: 'label' });

        const linked = this._control.connectedRender();
        const badgeCol = linked ? C.green : (this._control.render.link === 'down' ? C.amber : C.red);
        const badgeTxt = linked
            ? this._tr('Service Connected', '服务已连接')
            : (this._control.render.link === 'down' ? this._tr('Connecting…', '正在连接…') : this._tr('Service Offline', '服务未连接'));
        cv.roundRect(18, 88, RAIL_W - 36, 32, 8, '#0c1624');
        cv.strokeRoundRect(18, 88, RAIL_W - 36, 32, 8, 1, C.border);
        cv.circle(36, 104, 5, badgeCol);
        txt(badgeTxt, 50, 95, 16, badgeCol, { font: 'bold' });

        // Navigation Tabs (Level-1 Menu — supports both touch and rotary knob)
        let ty = 130;
        const tabH = 62;
        const inRail = this.focusZone === 'rail';
        TABS.forEach((tb, ti) => {
            const active = tb.id === this.tab;
            const railFocused = inRail && this.railIdx === ti;
            if (railFocused) {
                cv.fillGradH(0, ty, RAIL_W, tabH, '#8c2222', '#261018');
                cv.fillRect(0, ty, 6, tabH, C.red);
                cv.strokeRoundRect(2, ty + 1, RAIL_W - 4, tabH - 2, 4, 2, '#ff6b63');
            } else if (active) {
                cv.fillGradH(0, ty, RAIL_W, tabH, '#4a181c', '#130e16');
                cv.fillRect(0, ty, 4, tabH, '#b83835');
                cv.fillRect(0, ty + tabH - 1, RAIL_W, 1, '#5e2324');
            } else {
                cv.fillRect(18, ty + tabH - 1, RAIL_W - 36, 1, C.hairline);
            }
            const icCol = (railFocused || active) ? C.ink : C.aqua;
            const ix = 38, iy = ty + Math.round(tabH / 2);
            if (tb.id === 'overview') {
                cv.arc(ix, iy + 2, 12, 15, 220, 440, icCol);
                cv.line(ix, iy + 2, ix + 8, iy - 6, 2.5, icCol);
            } else if (tb.id === 'cluster_card') {
                cv.strokeRoundRect(ix - 14, iy - 9, 28, 18, 4, 2, icCol);
                cv.line(ix - 6, iy + 3, ix - 6, iy - 3, 2.2, icCol);
                cv.line(ix - 6, iy - 3, ix + 6, iy - 3, 2.2, icCol);
                cv.line(ix + 1, iy + 3, ix + 9, iy + 3, 2, C.aqua);
            } else if (tb.id === 'hud_map') {
                cv.strokeRoundRect(ix - 14, iy - 10, 28, 20, 5, 2, icCol);
                cv.polyline([[ix - 5, iy + 3], [ix, iy - 4], [ix + 5, iy + 3]], 2.5, icCol);
            } else if (tb.id === 'hud_bg') {
                cv.arc(ix, iy, 9.5, 12.5, 0, 360, icCol);
                cv.line(ix - 7, iy + 7, ix + 7, iy - 7, 2.4, C.red);
            } else if (tb.id === 'hud_card') {
                cv.polyline([[ix - 8, iy + 10], [ix - 8, iy - 4], [ix + 8, iy - 4]], 2.8, icCol);
                cv.polyline([[ix + 3, iy - 10], [ix + 10, iy - 4], [ix + 3, iy + 2]], 2.5, icCol);
            } else {
                cv.line(ix - 11, iy - 7, ix + 11, iy - 7, 2.5, icCol);
                cv.line(ix - 11, iy, ix + 11, iy, 2.5, icCol);
                cv.line(ix - 11, iy + 7, ix + 11, iy + 7, 2.5, icCol);
            }
            txt(this._tr(tb.label, tb.zh), 66, ty + 19, 20, (railFocused || active) ? C.ink : '#cfe0f5', { font: (railFocused || active) ? 'bold' : 'label' });
            if (railFocused) {
                txt('›', RAIL_W - 18, ty + 16, 24, '#ff8f88', { align: 'right', font: 'bold' });
            }
            addHit(0, ty, RAIL_W, tabH, () => {
                this.railIdx = ti;
                this.focusZone = 'content';
                if (this.tab !== tb.id) {
                    this.tab = tb.id;
                    this.focusIdx = 0;
                    this.scrollY = 0;
                    this.editingSlider = null;
                    this.editingDpad = null;
                }
                this.requestRedraw();
            });
            ty += tabH + 4;
        });

        // Dedicated Exit App button at bottom of Level-1 rail (touch + rotary selectable)
        const exitY = ty + 8;
        const exitH = 50;
        const exitFocused = inRail && this.railIdx === TABS.length;
        cv.fillRect(18, ty + 1, RAIL_W - 36, 1, C.border);
        if (exitFocused) {
            cv.fillGradH(14, exitY, RAIL_W - 28, exitH, '#b82525', '#4a1216');
            cv.strokeRoundRect(14, exitY, RAIL_W - 28, exitH, 10, 2, '#ff7870');
        } else {
            cv.roundRect(14, exitY, RAIL_W - 28, exitH, 10, '#200f14');
            cv.strokeRoundRect(14, exitY, RAIL_W - 28, exitH, 10, 1, '#6e282b');
        }
        // Exit doorway + arrow vector icon
        const ex = 40, ey = exitY + Math.round(exitH / 2);
        const exCol = exitFocused ? C.ink : '#ff7b73';
        cv.polyline([[ex + 2, ey - 9], [ex - 8, ey - 9], [ex - 8, ey + 9], [ex + 2, ey + 9]], 2.2, exCol);
        cv.line(ex - 2, ey, ex + 10, ey, 2.4, exCol);
        cv.polyline([[ex + 5, ey - 5], [ex + 10, ey], [ex + 5, ey + 5]], 2.2, exCol);
        txt(this._tr('Exit App', '退出程序'), 66, exitY + 14, 19, exitFocused ? C.ink : '#ffb3ae', { font: 'bold' });
        if (exitFocused) {
            txt(this._tr('Press', '按下退出'), RAIL_W - 26, exitY + 16, 14, '#ffd0cc', { align: 'right', font: 'bold' });
        }
        addHit(14, exitY, RAIL_W - 28, exitH, () => {
            this._exitApp();
        });

        // Subtle iDrive rotary guide footer on rail
        const clsY = H - 36;
        const inSub = this.focusZone === 'sub';
        const railTip = exitFocused
            ? this._tr('Press knob to Exit App', '按下旋钮退出小程序')
            : inRail
                ? this._tr('Turn: L1 / Exit · Press: Enter', '旋转选一级/退出 · 按下确认')
                : inSub
                    ? this._tr('Turn: Sub-item · Press: OK · Left: Back', '旋转选子项 · 按确认 · 左拨返回')
                    : this._tr('Turn: Item · Press: Select · Left: L1', '旋转选二级 · 按下选子项 · 左拨回一级');
        txt(railTip, RAIL_W / 2, clsY + 4, 13, exitFocused ? '#ff8f88' : C.dim, { align: 'center', font: exitFocused ? 'bold' : 'label' });

        // 3. Center Controls Area
        const mainX = RAIL_W + 24;
        const mainW = W - RAIL_W - PREVIEW_W - 48;
        const curTabObj = TABS.find((x) => x.id === this.tab) || TABS[0];
        txt(this._tr(curTabObj.label, curTabObj.zh), mainX, 20, 28, C.ink, { font: 'bold' });
        const navHint = exitFocused
            ? this._tr('Press to exit back to BMW iDrive menu', '按下确认退出小程序并返回宝马主界面')
            : inRail
                ? this._tr('Turn: L1 Menu · Press/Right: Enter L2 · Bottom: Exit', '旋转切一级 · 按下/右拨进二级 · 底部可退出')
                : inSub
                    ? this._tr('Turn: Select sub-item · Press: Confirm · Left: Back', '旋转选择子项 · 按下确认功能 · 左拨返回二级')
                    : this._tr('Turn: Select item · Press: Enter sub-item · Left: Back L1', '旋转选二级 · 按下选择子项 · 左拨回到一级');
        txt(navHint, mainX + mainW, 30, 14, exitFocused ? '#ff8f88' : C.muted, { align: 'right', font: exitFocused ? 'bold' : 'label' });
        cv.fillRect(mainX, 66, mainW, 1, C.border);

        const items = this._buildItems();
        if (this.focusIdx >= items.length) this.focusIdx = Math.max(0, items.length - 1);
        const listTop = 80;
        const listH = H - listTop - 16;
        const rowH = 82;
        const rowGap = 10;
        const totalH = items.length * (rowH + rowGap) - rowGap;
        this.maxScroll = Math.max(0, totalH - listH);
        this.scrollY = clamp(this.scrollY, 0, this.maxScroll);

        cv.setClip(mainX - 4, listTop, mainW + 16, listH);
        items.forEach((it, idx) => {
            const ry = listTop + idx * (rowH + rowGap) - this.scrollY;
            if (ry + rowH < listTop || ry > listTop + listH) return;
            const focused = !inRail && idx === this.focusIdx;
            const editing = inSub && idx === this.focusIdx;
            const enabled = it.enabled !== false;

            // Card background
            if (editing) {
                cv.roundRect(mainX, ry, mainW, rowH, 10, '#10273e');
                cv.strokeRoundRect(mainX, ry, mainW, rowH, 10, 2, C.aqua);
            } else if (focused) {
                cv.fillGradH(mainX, ry, mainW, rowH, C.cardSelTop, C.cardSelBot);
                cv.fillRect(mainX, ry + 6, 4, rowH - 12, C.red);
                cv.strokeRoundRect(mainX, ry, mainW, rowH, 10, 1.5, '#b83c3a');
            } else {
                cv.fillGradV(mainX, ry, mainW, rowH, C.cardTop, C.cardBot);
                cv.strokeRoundRect(mainX, ry, mainW, rowH, 10, 1, C.border);
            }

            const titleCol = enabled ? C.ink : C.dim;
            const subCol = enabled ? C.muted : '#41556b';

            if (it.type === 'pills') {
                const opts = it.options || [];
                const hasSwatch = opts.some((op) => !!op.swatch);
                const pillFontSz = opts.length > 4 ? 14 : 16;
                const pillFontObj = fonts.get('bold', pillFontSz);
                const rawWidths = opts.map((op) => {
                    const lw = Math.ceil(fonts.measureMixed(pillFontObj, pillFontSz, String(op.l || '')));
                    const minW = opts.length <= 2 ? 152 : (opts.length <= 4 ? 96 : 62);
                    return Math.max(minW, lw + (hasSwatch ? 34 : 26));
                });
                const gap = 6;
                const totalGap = Math.max(0, opts.length - 1) * gap;
                const maxAreaW = Math.min(opts.length > 4 ? 640 : 556, mainW - 310);
                const sumRaw = rawWidths.reduce((a, b) => a + b, 0);
                const pillWidths = sumRaw + totalGap <= maxAreaW
                    ? rawWidths
                    : rawWidths.map((w) => Math.max(54, Math.floor(w * (maxAreaW - totalGap) / sumRaw)));
                const pillAreaW = pillWidths.reduce((a, b) => a + b, 0) + totalGap;
                const px0 = mainX + mainW - pillAreaW - 14;
                const leftRoom = px0 - (mainX + 18) - 12;
                const fitText = (str, sz, fontName) => {
                    str = String(str || '');
                    const fo = fonts.get(fontName, sz);
                    if (!str || fonts.measureMixed(fo, sz, str) <= leftRoom) return str;
                    let s = str;
                    while (s.length > 1 && fonts.measureMixed(fo, sz, s + '…') > leftRoom) s = s.slice(0, -1);
                    return s + '…';
                };
                txt(fitText(it.label, 20, 'bold'), mainX + 18, ry + 14, 20, titleCol, { font: 'bold' });
                txt(fitText(it.sub || '', 15, 'label'), mainX + 18, ry + 46, 15, subCol, { font: 'label' });
                const py = ry + 19, ph = 44;
                let curX = px0;
                opts.forEach((op, oi) => {
                    const pw = pillWidths[oi];
                    const bx = curX;
                    curX += pw + gap;
                    const sel = op.v === it.value;
                    const subFocused = editing && this.subIdx === oi;
                    if (subFocused) {
                        cv.fillGradV(bx, py, pw, ph, '#8c2424', '#401418');
                        cv.strokeRoundRect(bx, py, pw, ph, 8, 2.2, '#ffffff');
                    } else if (sel) {
                        cv.fillGradV(bx, py, pw, ph, enabled ? C.pillOnTop : '#243242', enabled ? C.pillOnBot : '#1b2633');
                        cv.strokeRoundRect(bx, py, pw, ph, 8, 1.5, enabled ? (op.swatch || C.aqua) : C.dim);
                    } else {
                        cv.roundRect(bx, py, pw, ph, 8, C.pillBg);
                        cv.strokeRoundRect(bx, py, pw, ph, 8, 1, C.border);
                    }
                    if (op.swatch) {
                        cv.circle(bx + 13, py + Math.round(ph / 2), 5, enabled ? op.swatch : C.dim);
                        txt(op.l, bx + Math.round((pw + 16) / 2), py + 15, pillFontSz, (subFocused || sel) ? C.ink : (enabled ? '#b8cde3' : C.dim), { align: 'center', font: (subFocused || sel) ? 'bold' : 'label' });
                    } else {
                        txt(op.l, bx + pw / 2, py + 13, pillFontSz, (subFocused || sel) ? C.ink : (enabled ? '#b8cde3' : C.dim), { align: 'center', font: (subFocused || sel) ? 'bold' : 'label' });
                    }
                    if (enabled) {
                        addHit(bx, py, pw, ph, () => {
                            this.focusZone = 'content';
                            this.focusIdx = idx;
                            this.subIdx = oi;
                            it.onSet(op.v);
                            this.requestRedraw();
                        });
                    }
                });
            } else if (it.type === 'toggle') {
                txt(it.label, mainX + 18, ry + 14, 20, titleCol, { font: 'bold' });
                txt(it.sub || '', mainX + 18, ry + 46, 15, subCol, { font: 'label' });
                const sw = 74, sh = 36, sx = mainX + mainW - sw - 20, sy = ry + 23;
                const on = !!it.value;
                cv.roundRect(sx, sy, sw, sh, 18, on ? (enabled ? '#175e46' : '#1b3830') : '#131f30');
                cv.strokeRoundRect(sx, sy, sw, sh, 18, 1.5, on ? (enabled ? C.green : C.dim) : C.borderHi);
                cv.circle(on ? sx + sw - 18 : sx + 18, sy + 18, 13, on ? (enabled ? C.green : C.muted) : '#6d849e');
                if (enabled) {
                    addHit(mainX, ry, mainW, rowH, () => {
                        this.focusZone = 'content';
                        this.focusIdx = idx;
                        it.onToggle();
                        this.requestRedraw();
                    });
                }
            } else if (it.type === 'slider') {
                txt(it.label, mainX + 18, ry + 9, 19, titleCol, { font: 'bold' });
                txt(it.display, mainX + mainW - 18, ry + 8, 21, enabled ? C.aqua : C.dim, { align: 'right', font: 'bold' });
                txt(it.sub || '', mainX + 18, ry + 34, 14, subCol, { font: 'label' });
                const tx = mainX + 20, tw = mainW - 40, tyBar = ry + 61, th = 10;
                const frac = it.maxSteps > 0 ? clamp(it.step / it.maxSteps, 0, 1) : 0;
                cv.roundRect(tx, tyBar, tw, th, 5, C.trackBg);
                const fw = Math.max(10, Math.round(tw * frac));
                if (enabled) cv.fillGradH(tx, tyBar, fw, th, '#1f78c8', C.aqua);
                else cv.roundRect(tx, tyBar, fw, th, 5, '#2b3d52');
                const kx = tx + Math.round(tw * frac);
                cv.circle(kx, tyBar + 5, 11, enabled ? '#ffffff' : C.dim);
                cv.circle(kx, tyBar + 5, 5, enabled ? C.cyan : '#334455');
                if (enabled) {
                    const meta = {
                        x: tx, w: tw, maxSteps: it.maxSteps,
                        onStep: (st, opts) => { this.focusZone = 'content'; this.focusIdx = idx; it.onStep(st, opts); this.requestRedraw(); },
                    };
                    addHit(mainX, ry, mainW, rowH, (px, _py, opts) => {
                        const f = clamp((px - tx) / tw, 0, 1);
                        meta.onStep(Math.round(f * it.maxSteps), opts);
                    }, meta);
                }
            } else if (it.type === 'dpad') {
                txt(it.label, mainX + 18, ry + 14, 20, titleCol, { font: 'bold' });
                const dpadSub = editing
                    ? this._tr('Turn: pick direction · Press: move · Left: back', '旋转选方向子项 · 按下微移 · 左拨返回二级')
                    : (it.sub || '');
                txt(dpadSub, mainX + 18, ry + 46, 16, enabled ? C.aqua : subCol, { font: 'label' });
                const dirs = [
                    ['left', this._tr('Left', '左移')],
                    ['right', this._tr('Right', '右移')],
                    ['up', this._tr('Up', '上移')],
                    ['down', this._tr('Down', '下移')],
                    ['centre', this._tr('Centre', '居中')],
                ];
                const bw = 80, bh = 44, gap = 6;
                const x0 = mainX + mainW - (dirs.length * (bw + gap)) - 8;
                const by = ry + 19;
                dirs.forEach(([d, lbl], di) => {
                    const bx = x0 + di * (bw + gap);
                    const subFocused = editing && this.subIdx === di;
                    if (subFocused) {
                        cv.fillGradV(bx, by, bw, bh, '#8c2424', '#401418');
                        cv.strokeRoundRect(bx, by, bw, bh, 8, 2.2, '#ffffff');
                    } else {
                        cv.roundRect(bx, by, bw, bh, 8, d === 'centre' ? '#14263b' : C.pillBg);
                        cv.strokeRoundRect(bx, by, bw, bh, 8, 1.2, enabled ? C.borderHi : C.border);
                    }
                    txt(lbl, bx + bw / 2, by + 13, 16, (subFocused || enabled) ? C.ink : C.dim, { align: 'center', font: 'bold' });
                    if (enabled) {
                        addHit(bx, by, bw, bh, () => {
                            this.focusZone = 'content';
                            this.focusIdx = idx;
                            this.subIdx = di;
                            it.onDir(d);
                            this.requestRedraw();
                        });
                    }
                });
            } else if (it.type === 'action') {
                txt(it.label, mainX + 18, ry + 14, 20, titleCol, { font: 'bold' });
                txt(it.sub || '', mainX + 18, ry + 46, 15, subCol, { font: 'label' });
                const bw = 148, bh = 44, bx = mainX + mainW - bw - 16, by = ry + 19;
                cv.roundRect(bx, by, bw, bh, 8, it.danger && enabled ? '#5e1a1b' : '#14263b');
                cv.strokeRoundRect(bx, by, bw, bh, 8, 1.5, it.danger && enabled ? C.red : (enabled ? C.aqua : C.border));
                txt(it.btnLabel, bx + bw / 2, by + 13, 17, enabled ? C.ink : C.dim, { align: 'center', font: 'bold' });
                if (enabled) {
                    addHit(bx, by, bw, bh, () => { this.focusZone = 'content'; this.focusIdx = idx; it.onClick(); this.requestRedraw(); });
                }
            } else if (it.type === 'action2') {
                txt(it.label, mainX + 18, ry + 14, 20, C.ink, { font: 'bold' });
                txt(it.sub || '', mainX + 18, ry + 46, 15, C.muted, { font: 'label' });
                const bw = 116, bh = 44, by = ry + 19;
                const b2x = mainX + mainW - bw - 14, b1x = b2x - bw - 10;
                const f1 = editing && this.subIdx === 0;
                const f2 = editing && this.subIdx === 1;
                cv.roundRect(b1x, by, bw, bh, 8, f1 ? '#8c2424' : (it.enabled1 ? '#143b5c' : C.pillBg));
                cv.strokeRoundRect(b1x, by, bw, bh, 8, f1 ? 2.2 : 1.2, f1 ? '#ffffff' : (it.enabled1 ? C.aqua : C.border));
                txt(it.btn1, b1x + bw / 2, by + 13, 16, (f1 || it.enabled1) ? C.ink : C.dim, { align: 'center', font: 'bold' });
                if (it.enabled1) addHit(b1x, by, bw, bh, () => { this.focusZone = 'content'; this.focusIdx = idx; it.on1(); this.requestRedraw(); });
                cv.roundRect(b2x, by, bw, bh, 8, f2 ? '#8c2424' : (it.enabled2 ? '#4d1a1c' : C.pillBg));
                cv.strokeRoundRect(b2x, by, bw, bh, 8, f2 ? 2.2 : 1.2, f2 ? '#ffffff' : (it.enabled2 ? C.red : C.border));
                txt(it.btn2, b2x + bw / 2, by + 13, 16, (f2 || it.enabled2) ? C.ink : C.dim, { align: 'center', font: 'bold' });
                if (it.enabled2) addHit(b2x, by, bw, bh, () => { this.focusZone = 'content'; this.focusIdx = idx; it.on2(); this.requestRedraw(); });
            }
        });
        cv.clearClip();

        // Scrollbar if needed
        if (this.maxScroll > 0) {
            const sbx = mainX + mainW + 6;
            const barH = Math.max(48, Math.round(listH * (listH / totalH)));
            const barY = listTop + Math.round((listH - barH) * (this.scrollY / this.maxScroll));
            cv.roundRect(sbx, listTop, 5, listH, 3, '#101b2b');
            cv.roundRect(sbx, barY, 5, barH, 3, C.aqua);
        }

        // 4. Right Live HUD Windshield Preview & Quick Actions Panel
        const px = W - PREVIEW_W;
        cv.fillRect(px, 0, 1, H, C.border);
        cv.fillGradV(px + 1, 3, PREVIEW_W - 1, H - 3, '#070e1a', '#050912');

        const cardX = px + 22, cardW = PREVIEW_W - 44;
        txt(this._tr('HUD Live Preview', 'HUD 实景模拟预览'), cardX, 22, 22, C.ink, { font: 'bold' });

        // Windshield preview viewport (412 x 252)
        const vy = 64, vw = cardW, vh = 252;
        cv.fillGradV(cardX, vy, vw, vh, C.windshieldTop, C.windshieldBot);
        cv.strokeRoundRect(cardX, vy, vw, vh, 12, 1.5, C.borderHi);
        // Subtle road horizon perspective lines
        cv.line(cardX + 30, vy + vh - 2, cardX + vw / 2 - 42, vy + 92, 1, '#15273d');
        cv.line(cardX + vw - 30, vy + vh - 2, cardX + vw / 2 + 42, vy + 92, 1, '#15273d');

        const c = this._control;
        const mapMode = c.hudMapMode() || 'junction';
        const showCard = c.hudCard() !== false;
        const darkPlate = c.hudCardPlate() === true;
        const bgMode = c.hudBgMode() || 'auto';
        const bgFade = c.hudSliderValue('hud_bg_fade');
        const bgTop = c.hudSliderValue('hud_bg_top');
        const bgBot = c.hudSliderValue('hud_bg_bottom');
        const fadePct = bgMode === 'off' ? 0 : (bgFade == null ? 100 : bgFade);

        // Adjustable top & bottom reserved strips for HUD map (exact 800x480 proportional mapping)
        const hudSx = vw / 800, hudSy = vh / 480;
        const ceilPx = clamp(c.hudSliderValue('hud_ceil_y') == null ? 80 : c.hudSliderValue('hud_ceil_y'), 0, 240);
        const floorPx = clamp(c.hudSliderValue('hud_floor_y') == null ? 90 : c.hudSliderValue('hud_floor_y'), 0, 200);
        let mapTopY = vy + Math.round(ceilPx * hudSy);
        let mapFloorY = vy + vh - Math.round(floorPx * hudSy);
        const minBandPx = Math.round(120 * hudSy);
        if (mapTopY + minBandPx > mapFloorY) mapTopY = Math.max(vy, mapFloorY - minBandPx);
        if (ceilPx > 0) {
            cv.line(cardX + 10, mapTopY, cardX + vw - 10, mapTopY, 1, '#244162');
        }
        if (floorPx > 0) {
            cv.line(cardX + 10, mapFloorY, cardX + vw - 10, mapFloorY, 1, '#244162');
        }
        // Real-car G38 HUD calibrated stock limit (60) + digital speed (58 km/h)
        const limX = cardX + Math.round(132 * hudSx), limY = vy + Math.round(360 * hudSy);
        cv.strokeRoundRect(limX - 11, limY - 11, 22, 22, 11, 2, '#ff4d45');
        txt('60', limX, limY - 7, 11, '#eef5ff', { align: 'center', font: 'bold' });
        txt('58 km/h', cardX + Math.round(215 * hudSx), limY - 9, 15, '#ff6d59', { font: 'bold' });

        // Simulated HUD Map area (exact 1:1 map_feed.cpp quad(800,480) scaled to preview viewport)
        if (mapMode !== 'card_only') {
            const wpct = c.hudSizeStep() != null ? (30 + c.hudSizeStep() * 5) : 57;
            let fullMw = Math.round(vw * clamp(wpct, 30, 85) / 100);
            let mh = Math.round(fullMw * (480 / 1088) * (hudSy / hudSx));
            const bandH = Math.max(24, mapFloorY - mapTopY);
            if (mh > bandH) {
                mh = bandH;
                fullMw = Math.round(mh * (1088 / 480) * (hudSx / hudSy));
            }
            const cropL = clamp(c.hudSliderValue('hud_crop_left') == null ? 24 : c.hudSliderValue('hud_crop_left'), 0, 45);
            let cropR = clamp(c.hudSliderValue('hud_crop_right') == null ? 0 : c.hudSliderValue('hud_crop_right'), 0, 45);
            if (cropL + cropR > 65) cropR = 65 - cropL;
            const cutL = Math.round(fullMw * cropL / 100);
            const mw = Math.max(36, Math.round(fullMw * (100 - cropL - cropR) / 100));
            const off = c.hudOffset() || [0, 0];
            const fullMx = Math.round(cardX + (vw - fullMw) / 2 + off[0] * hudSx);
            const mx = clamp(fullMx + cutL, cardX + 2, cardX + vw - mw - 2);
            const baseMy = clamp(Math.round(vy + (vh - mh) / 2), mapTopY, mapFloorY - mh);
            const my = clamp(Math.round(baseMy + off[1] * hudSy), mapTopY, mapFloorY - mh);
            // Background opacity decreases as fadePct approaches 100%
            const bgAlpha = Math.round((100 - fadePct) * 1.9);
            if (bgAlpha > 6) {
                cv.roundRect(mx, my, mw, mh, 8, [68, 86, 108, bgAlpha]);
            }
            cv.strokeRoundRect(mx, my, mw, mh, 8, 1, fadePct >= 80 ? '#1b3552' : '#58708a');
            // Simulated crisp blue navigation route + white lane markings
            const rcx = mx + Math.round(mw * 0.5);
            cv.polyline([[rcx, my + mh - 6], [rcx, my + Math.round(mh * 0.42)], [rcx + Math.round(mw * 0.24), my + Math.round(mh * 0.26)]], 6, '#2e90ff');
            cv.line(rcx - 16, my + mh - 8, rcx - 16, my + 12, 1.5, '#d9ecff');
            cv.line(rcx + 16, my + mh - 8, rcx + 16, my + Math.round(mh * 0.55), 1.5, '#d9ecff');
            // Top & bottom edge feather visual indicators
            if (bgMode !== 'off' && (bgTop == null || bgTop > 0)) {
                const fh = Math.max(6, Math.round((bgTop == null ? 28 : bgTop) * 0.45));
                cv.fillGradV(mx, my, mw, Math.min(mh >> 1, fh), [5, 11, 20, 220], [5, 11, 20, 0]);
            }
            if (bgMode !== 'off' && (bgBot == null || bgBot > 0)) {
                const fhb = Math.max(6, Math.round((bgBot == null ? 20 : bgBot) * 0.45));
                const bh = Math.min(mh >> 1, fhb);
                cv.fillGradV(mx, my + mh - bh, mw, bh, [5, 11, 20, 0], [5, 11, 20, 220]);
            }
        }

        // Simulated HUD Guidance Bar (Arrow, Road, ETA + Vector Lane Row under Arrow/Road)
        if (showCard) {
            const swap = c.hudCardSwap() === true;
            const showA = c.hudShowArrow() !== false;
            const showR = c.hudShowRoad() !== false;
            const showE = c.hudShowEta() !== false;
            const showL = c.hudShowLanes() !== false;
            const aCol = (CARD_COLORS[c.hudArrowColor() || 0] || CARD_COLORS[0]).hex;
            const tSpec = CARD_COLORS[c.hudTextColor() || 0] || CARD_COLORS[0];
            const cOff = c.hudCardOffset() || [0, 0];
            const aOff = c.hudArrowOffset() || [0, 0];
            const rOff = c.hudRoadOffset() || [0, 0];
            const eOff = c.hudEtaOffset() || [0, 0];
            const aSc = clamp((c.hudSliderValue('hud_arrow_size') || 115) / 100, 0.75, 2.0);
            const rSc = clamp((c.hudSliderValue('hud_road_size') || 100) / 100, 0.75, 1.5);
            const eSc = clamp((c.hudSliderValue('hud_eta_size') || 100) / 100, 0.75, 1.5);
            const barCx = cardX + vw / 2 + cOff[0] * hudSx;
            const barCy = vy + Math.round(128 * hudSy) + cOff[1] * hudSy;
            let laneAnchorX = Math.round(barCx + (swap ? -20 : -182) * hudSx - 20);
            let laneAnchorY = Math.round(barCy + 24);

            if (showA) {
                const aw = Math.round(76 * hudSx * aSc), ah = Math.round(76 * hudSy * aSc);
                const acx = clamp(Math.round(barCx + (swap ? -20 : -182) * hudSx + aOff[0] * hudSx), cardX + aw / 2 + 2, cardX + vw - aw / 2 - 2);
                const acy = clamp(Math.round(barCy + aOff[1] * hudSy), vy + ah / 2 + 2, vy + vh - ah / 2 - 2);
                laneAnchorX = acx - Math.round(aw / 2) + 2;
                laneAnchorY = Math.max(laneAnchorY, acy + Math.round(ah / 2) + 4);
                if (darkPlate) {
                    cv.roundRect(acx - aw / 2, acy - ah / 2, aw, ah, 8, [14, 18, 28, 215]);
                    cv.strokeRoundRect(acx - aw / 2, acy - ah / 2, aw, ah, 8, 1, '#2d435e');
                }
                const as = Math.round(13 * aSc);
                cv.polyline([
                    [acx + Math.round(5 * aSc), acy + as],
                    [acx + Math.round(5 * aSc), acy - Math.round(9 * aSc)],
                    [acx - Math.round(6 * aSc), acy - Math.round(9 * aSc)],
                    [acx - Math.round(6 * aSc), acy + Math.round(3 * aSc)]
                ], Math.max(2.5, 3.0 * aSc), aCol);
                cv.polyline([
                    [acx - Math.round(11 * aSc), acy - Math.round(2 * aSc)],
                    [acx - Math.round(6 * aSc), acy + Math.round(5 * aSc)],
                    [acx - Math.round(1 * aSc), acy - Math.round(2 * aSc)]
                ], Math.max(2.0, 2.5 * aSc), aCol);
            }

            if (showR) {
                const rw = Math.round(196 * hudSx * rSc), rh = Math.round(64 * hudSy * rSc);
                const rcx = clamp(Math.round(barCx + (swap ? 122 : -40) * hudSx + rOff[0] * hudSx), cardX + rw / 2 + 2, cardX + vw - rw / 2 - 2);
                const rcy = clamp(Math.round(barCy + rOff[1] * hudSy), vy + rh / 2 + 2, vy + vh - rh / 2 - 2);
                laneAnchorY = Math.max(laneAnchorY, rcy + Math.round(rh / 2) + 4);
                if (darkPlate) {
                    cv.roundRect(rcx - rw / 2, rcy - rh / 2, rw, rh, 8, [14, 18, 28, 215]);
                    cv.strokeRoundRect(rcx - rw / 2, rcy - rh / 2, rw, rh, 8, 1, '#2d435e');
                }
                const rTopSz = Math.round(16 * rSc), rBotSz = Math.round(13 * rSc);
                const rx0 = rcx - rw / 2 + 8;
                txt('113', rx0, rcy - Math.round(20 * rSc), rTopSz, tSpec.hex, { font: 'bold' });
                txt('m', rx0 + Math.round(34 * rSc), rcy - Math.round(17 * rSc), Math.round(13 * rSc), tSpec.accent, { font: 'bold' });
                txt(this._tr('Jingu North Rd', '进入 金谷北路'), rx0, rcy + Math.round(2 * rSc), rBotSz, tSpec.sub, { font: 'label' });
            }

            if (showL) {
                // Vector lane guidance row: top_left = under main turn arrow; bottom_right = below HUD map clear of left speed
                const lSc = clamp((c.hudSliderValue('hud_speed_arrow_size') || 100) / 100, 0.6, 1.6);
                const lOff = c.hudLanesOffset() || [0, 0];
                const topLeftMode = c.hudLanesAnchor() === 'top_left';
                const slotW = Math.round(28 * lSc), lh = Math.round(30 * lSc);
                const totalW = slotW * 3;
                const baseCx = topLeftMode ? (laneAnchorX + Math.round(totalW / 2)) : (cardX + vw / 2 + Math.round(56 * (vw / 800)));
                const baseLy = topLeftMode ? laneAnchorY : (vy + Math.round((480 - 124) * (vh / 480)) - Math.round(lh / 2));
                const lcx = clamp(Math.round(baseCx + lOff[0] * (vw / 800)), cardX + totalW / 2 + 6, cardX + vw - totalW / 2 - 6);
                const lx0 = lcx - Math.round(totalW / 2);
                const ly0 = clamp(Math.round(baseLy + lOff[1] * (vh / 480)), vy + 6, vy + vh - lh - 4);
                const barY = ly0 + lh - 2;
                for (let di = 0; di <= 3; di++) {
                    const dx = lx0 + di * slotW;
                    cv.line(dx, ly0 + 3, dx, ly0 + Math.round(10 * lSc), 1, '#58748c');
                    cv.line(dx, ly0 + Math.round(14 * lSc), dx, ly0 + Math.round(21 * lSc), 1, '#58748c');
                }
                // Lane 0: straight (non-recommended muted cyan-blue)
                const c0 = lx0 + Math.round(slotW * 0.5);
                cv.line(c0, ly0 + Math.round(21 * lSc), c0, ly0 + Math.round(7 * lSc), Math.max(1.8, 2.2 * lSc), '#6eb8d6');
                cv.polyline([[c0 - Math.round(4 * lSc), ly0 + Math.round(11 * lSc)], [c0, ly0 + Math.round(5 * lSc)], [c0 + Math.round(4 * lSc), ly0 + Math.round(11 * lSc)]], Math.max(1.5, 1.8 * lSc), '#6eb8d6');
                // Lane 1: U-turn (recommended white + cyan underline bar)
                const c1 = lx0 + Math.round(slotW * 1.5);
                cv.polyline([[c1 + Math.round(3 * lSc), ly0 + Math.round(21 * lSc)], [c1 + Math.round(3 * lSc), ly0 + Math.round(7 * lSc)], [c1 - Math.round(4 * lSc), ly0 + Math.round(7 * lSc)], [c1 - Math.round(4 * lSc), ly0 + Math.round(15 * lSc)]], Math.max(1.8, 2.2 * lSc), aCol);
                cv.polyline([[c1 - Math.round(7 * lSc), ly0 + Math.round(12 * lSc)], [c1 - Math.round(4 * lSc), ly0 + Math.round(17 * lSc)], [c1 - Math.round(1 * lSc), ly0 + Math.round(12 * lSc)]], Math.max(1.5, 1.8 * lSc), aCol);
                cv.line(c1 - Math.round(8 * lSc), barY, c1 + Math.round(8 * lSc), barY, Math.max(2.2, 3 * lSc), '#4ee0f8');
                // Lane 2: compound Left + U-turn (recommended white + cyan underline bar)
                const c2 = lx0 + Math.round(slotW * 2.5);
                cv.polyline([[c2 + Math.round(4 * lSc), ly0 + Math.round(21 * lSc)], [c2 + Math.round(4 * lSc), ly0 + Math.round(7 * lSc)], [c2 - Math.round(3 * lSc), ly0 + Math.round(7 * lSc)], [c2 - Math.round(3 * lSc), ly0 + Math.round(15 * lSc)]], Math.max(1.8, 2.2 * lSc), aCol);
                cv.polyline([[c2 - Math.round(6 * lSc), ly0 + Math.round(12 * lSc)], [c2 - Math.round(3 * lSc), ly0 + Math.round(17 * lSc)], [c2, ly0 + Math.round(12 * lSc)]], Math.max(1.4, 1.6 * lSc), aCol);
                cv.line(c2 + Math.round(4 * lSc), ly0 + Math.round(7 * lSc), c2 - Math.round(8 * lSc), ly0 + Math.round(7 * lSc), Math.max(1.5, 1.8 * lSc), aCol);
                cv.line(c2 - Math.round(8 * lSc), barY, c2 + Math.round(8 * lSc), barY, Math.max(2.2, 3 * lSc), '#4ee0f8');
            }

            if (showE) {
                const ew = Math.round(224 * hudSx * eSc), eh = Math.round(64 * hudSy * eSc);
                const ecx = clamp(Math.round(barCx + (swap ? -142 : 142) * hudSx + eOff[0] * hudSx), cardX + ew / 2 + 2, cardX + vw - ew / 2 - 2);
                const ecy = clamp(Math.round(barCy + eOff[1] * hudSy), vy + eh / 2 + 2, vy + vh - eh / 2 - 2);
                if (darkPlate) {
                    cv.roundRect(ecx - ew / 2, ecy - eh / 2, ew, eh, 8, [14, 18, 28, 215]);
                    cv.strokeRoundRect(ecx - ew / 2, ecy - eh / 2, ew, eh, 8, 1, '#2d435e');
                }
                const eTopSz = Math.round(15 * eSc), eBotSz = Math.round(12 * eSc);
                txt('14:25', ecx, ecy - Math.round(20 * eSc), eTopSz, tSpec.hex, { align: 'center', font: 'bold' });
                txt(this._tr('12.6 km · 18 min', '12.6 km · 18 分钟'), ecx, ecy + Math.round(2 * eSc), eBotSz, tSpec.accent, { align: 'center', font: 'label' });
            }
        }

        // Mode pill inside preview footer
        const modeTxt = mapMode === 'always'
            ? this._tr('Always-On HUD Map', '全屏常驻去背地图')
            : mapMode === 'card_only'
                ? this._tr('Guidance Bar Only', '仅显示指引条')
                : this._tr(`Junction Popup <= ${c.hudTriggerM() || 350}m`, `路口自动弹出 ≤ ${c.hudTriggerM() || 350} 米`);
        txt(modeTxt, cardX + vw / 2, vy + vh + 12, 16, C.aqua, { align: 'center', font: 'bold' });

        // Prominent 1-Tap Windshield Live Preview Button
        const pbtnY = vy + vh + 44, pbtnH = 56;
        const prevOn = c.hudPreviewActive();
        const prevOk = c.canChangeHudConfig();
        cv.fillGradH(cardX, pbtnY, cardW, pbtnH, prevOn ? '#8e211e' : (prevOk ? '#155482' : '#121c29'), prevOn ? '#451214' : (prevOk ? '#0e3657' : '#0d141f'));
        cv.strokeRoundRect(cardX, pbtnY, cardW, pbtnH, 10, 1.8, prevOn ? C.red : (prevOk ? C.aqua : C.border));
        txt(prevOn ? this._tr('Stop Live HUD Preview', '停止 HUD 实车预览') : this._tr('Live Preview on HUD (20 s)', '原地实时预览 HUD（20 秒）'),
            cardX + cardW / 2, pbtnY + 18, 19, prevOk ? C.ink : C.dim, { align: 'center', font: 'bold' });
        if (prevOk) {
            addHit(cardX, pbtnY, cardW, pbtnH, () => {
                c.toggleHudPreview();
                this.requestRedraw();
            });
        }

        // Live Status Summary Card
        const sy = pbtnY + pbtnH + 18, sh = H - sy - 20;
        cv.fillGradV(cardX, sy, cardW, sh, C.cardTop, C.cardBot);
        cv.strokeRoundRect(cardX, sy, cardW, sh, 10, 1, C.border);
        txt(this._tr('Live Status', '运行状态'), cardX + 16, sy + 16, 18, C.aqua, { font: 'bold' });
        txt(c.mapText(), cardX + 16, sy + 50, 16, C.ink, { font: 'label' });
        txt(c.hudText(), cardX + 16, sy + 78, 16, C.ink, { font: 'label' });
        const bgLeft = c.hudSliderValue('hud_bg_left');
        const bgRight = c.hudSliderValue('hud_bg_right');
        const bgSummary = bgMode === 'off'
            ? this._tr('BG Filter: Off', '去背景：关闭')
            : this._tr(`BG: ${bgMode} · T${bgTop == null ? 28 : bgTop}/B${bgBot == null ? 20 : bgBot}/L${bgLeft == null ? 24 : bgLeft}/R${bgRight == null ? 16 : bgRight}`,
                `去背景：${bgMode === 'auto' ? '自动日夜' : '自定义'} · 上${bgTop == null ? 28 : bgTop}/下${bgBot == null ? 20 : bgBot}/左${bgLeft == null ? 24 : bgLeft}/右${bgRight == null ? 16 : bgRight}`);
        txt(bgSummary, cardX + 16, sy + 108, 14, C.muted, { font: 'label' });
    }

    flush(force) {
        if (!this.shown || !this._gpuReady || !this.gpu || !this.gpu.ready) return;
        const now = Date.now();
        /* Respect mgu-render/1 VSync backpressure so rapid drags never queue stale frames. */
        if (!force && this.gpu.waiting && (now - this._lastFrameMs) < 250) {
            this._dirty = true;
            return;
        }
        this._dirty = false;
        this._lastFrameMs = now;
        try {
            this._rec.reset();
            this.renderTo(this._rec);
            const res = this._rec.finish();
            if (res && res.newAtlas) {
                this.gpu.atlas(res.newAtlas.id, res.newAtlas.w, res.newAtlas.h, res.newAtlas.alpha);
            }
            if (res && res.words && res.words.length) {
                this.gpu.frameWords(res.words);
            }
        } catch (err) {
            this._log.warn(`studio_ui flush failed, falling back to classic RHMI: ${err && err.message}`);
            this.classicOverride = true;
            this._hideNow();
            this._onClassic();
        }
    }

    _onTouch(phase, x, y) {
        if (phase === 'down') {
            for (let i = this._hits.length - 1; i >= 0; i--) {
                const h = this._hits[i];
                if (x >= h.x && x <= h.x + h.w && y >= h.y && y <= h.y + h.h) {
                    if (h.slider) {
                        this._touch = { mode: 'slider', slider: h.slider, startY: y, lastStep: null };
                        this._lastDragMs = Date.now();
                        h.fn(x, y, { liveOnly: true });
                        return;
                    }
                    this._touch = { mode: 'tap', hit: h, startX: x, startY: y, startScroll: this.scrollY, moved: false };
                    if (this.gpu && typeof this.gpu.ackInput === 'function') this.gpu.ackInput();
                    return;
                }
            }
            if (x > RAIL_W && x < this.w - PREVIEW_W) {
                this._touch = { mode: 'scroll', startY: y, startScroll: this.scrollY, moved: false };
                if (this.gpu && typeof this.gpu.ackInput === 'function') this.gpu.ackInput();
            }
        } else if (phase === 'move' && this._touch) {
            if (this._touch.mode === 'slider') {
                const now = Date.now();
                const s = this._touch.slider;
                const f = clamp((x - s.x) / s.w, 0, 1);
                const st = Math.round(f * s.maxSteps);
                if (st !== this._touch.lastStep && (now - this._lastDragMs) >= 45) {
                    this._touch.lastStep = st;
                    this._lastDragMs = now;
                    s.onStep(st, { liveOnly: true });
                }
            } else {
                const dy = y - this._touch.startY;
                if (Math.abs(dy) > 12) this._touch.moved = true;
                if (this._touch.moved && this.maxScroll > 0) {
                    this.scrollY = clamp(this._touch.startScroll - dy, 0, this.maxScroll);
                    this.requestRedraw();
                }
            }
        } else if (phase === 'up' && this._touch) {
            const tInfo = this._touch;
            this._touch = null;
            if (tInfo.mode === 'slider') {
                const s = tInfo.slider;
                const f = clamp((x - s.x) / s.w, 0, 1);
                s.onStep(Math.round(f * s.maxSteps));
                if (this._control && typeof this._control.flushPendingPersist === 'function') {
                    this._control.flushPendingPersist();
                }
            } else if (tInfo.mode === 'tap' && !tInfo.moved && tInfo.hit) {
                tInfo.hit.fn(x, y);
            }
        } else if (phase === 'cancel') {
            this._touch = null;
            if (this._control && typeof this._control.flushPendingPersist === 'function') {
                this._control.flushPendingPersist();
            }
        }
    }

    _exitApp() {
        this.focusZone = 'rail';
        this.subIdx = 0;
        this.editingSlider = null;
        this.editingDpad = null;
        this._hideNow();
        try { this._onExit(); } catch (e) { this._log.warn(`studio_ui onExit err: ${e && e.message}`); }
    }

    _scrollToFocus(itemsLen) {
        this.focusIdx = clamp(this.focusIdx, 0, Math.max(0, itemsLen - 1));
        const rowTop = this.focusIdx * 92;
        const listH = this.h - 96;
        if (rowTop < this.scrollY) this.scrollY = rowTop;
        else if (rowTop + 82 > this.scrollY + listH) this.scrollY = clamp(rowTop + 82 - listH, 0, this.maxScroll);
    }

    _enterContent() {
        if (this.railIdx === TABS.length) {
            this._exitApp();
            return;
        }
        this.tab = TABS[clamp(this.railIdx, 0, TABS.length - 1)].id;
        this.focusZone = 'content';
        this.focusIdx = 0;
        this.subIdx = 0;
        this.scrollY = 0;
        this.editingSlider = null;
        this.editingDpad = null;
    }

    _enterSubOrActivate(cur) {
        if (!cur) return;
        if (cur.type === 'toggle') {
            if (cur.enabled) cur.onToggle();
            return;
        }
        if (cur.type === 'action') {
            if (cur.enabled) cur.onClick();
            return;
        }
        if (cur.type === 'pills' && cur.enabled && cur.options && cur.options.length) {
            const ci = cur.options.findIndex((o) => o.v === cur.value);
            this.subIdx = ci >= 0 ? ci : 0;
            this.focusZone = 'sub';
            return;
        }
        if (cur.type === 'dpad' && cur.enabled) {
            this.subIdx = 0;
            this.editingDpad = cur.id;
            this.focusZone = 'sub';
            return;
        }
        if (cur.type === 'slider' && cur.enabled) {
            this.editingSlider = cur.id;
            this.focusZone = 'sub';
            return;
        }
        if (cur.type === 'action2' && (cur.enabled1 || cur.enabled2)) {
            this.subIdx = cur.enabled1 ? 0 : 1;
            this.focusZone = 'sub';
        }
    }

    _leaveSub() {
        if (this.editingSlider && this._control && typeof this._control.flushPendingPersist === 'function') {
            this._control.flushPendingPersist();
        }
        this.editingSlider = null;
        this.editingDpad = null;
        this.focusZone = 'content';
    }

    _onCcu(ev, fromRenderd) {
        if (!ev) return;
        const pb = Number(ev.press || 0);
        const df = Number(ev.tilt || 0);
        if (pb === 15 && df === 15) return; // no controller behind it
        const items = this._buildItems();
        const cur = items[this.focusIdx];

        let changed = false;
        // 1. Rotary encoder (CW +1 / CCW -1)
        if (typeof ev.knob === 'number') {
            let delta = 0;
            if (this._ccuState.knob !== null) {
                delta = ((ev.knob - this._ccuState.knob + 32768) & 0xffff) - 32768;
                if (Math.abs(delta) > 64) delta = 0;
            }
            this._ccuState.knob = ev.knob;
            if (delta !== 0) {
                const dir = Math.sign(delta);
                changed = true;
                if (this.focusZone === 'rail') {
                    // L1: rotate up/down through left navigation rail + bottom Exit button
                    this.railIdx = clamp(this.railIdx + dir, 0, TABS.length);
                    if (this.railIdx < TABS.length && this.tab !== TABS[this.railIdx].id) {
                        this.tab = TABS[this.railIdx].id;
                        this.focusIdx = 0;
                        this.subIdx = 0;
                        this.scrollY = 0;
                        this.editingSlider = null;
                        this.editingDpad = null;
                    }
                    this.requestRedraw();
                    return;
                }
                if (this.focusZone === 'sub' && cur) {
                    // L3: rotate through sub-items (pills / dpad / action2 / slider)
                    if (cur.type === 'slider' && cur.enabled) {
                        cur.onStep(clamp(cur.step + dir, 0, cur.maxSteps), { liveOnly: true });
                    } else if (cur.type === 'pills' && cur.options && cur.options.length) {
                        this.subIdx = clamp(this.subIdx + dir, 0, cur.options.length - 1);
                    } else if (cur.type === 'dpad') {
                        this.subIdx = clamp(this.subIdx + dir, 0, 4);
                    } else if (cur.type === 'action2') {
                        this.subIdx = clamp(this.subIdx + dir, 0, 1);
                    }
                    this.requestRedraw();
                    return;
                }
                // L2: rotate up/down through rows in active tab (never jumps back to rail)
                this.focusIdx = clamp(this.focusIdx + dir, 0, Math.max(0, items.length - 1));
                this._scrollToFocus(items.length);
                this.requestRedraw();
                return;
            }
        }

        // 2. Push button (press confirm)
        const pressDown = pb === 1 || pb === 2;
        if (pressDown && !this._ccuState.press) {
            changed = true;
            if (this.focusZone === 'rail') {
                // Press L1 tab -> enter L2 menu; press Exit button -> exit app
                this._enterContent();
                this.requestRedraw();
            } else if (this.focusZone === 'content') {
                // Press L2 item -> enter L3 sub-item selection (or toggle/execute immediately)
                this._enterSubOrActivate(cur);
                this.requestRedraw();
            } else if (this.focusZone === 'sub' && cur) {
                // Press in L3 -> confirm selected sub-item function
                if (cur.type === 'pills' && cur.enabled && cur.options && cur.options[this.subIdx]) {
                    cur.onSet(cur.options[this.subIdx].v);
                    this._leaveSub();
                } else if (cur.type === 'dpad' && cur.enabled) {
                    const dirs = ['left', 'right', 'up', 'down', 'centre'];
                    cur.onDir(dirs[clamp(this.subIdx, 0, 4)]);
                    // Stay in L3 so user can press repeatedly to fine-tune; Left tilt exits back to L2
                } else if (cur.type === 'slider') {
                    this._leaveSub();
                } else if (cur.type === 'action2') {
                    if (this.subIdx === 0 && cur.enabled1) cur.on1();
                    else if (this.subIdx === 1 && cur.enabled2) cur.on2();
                    this._leaveSub();
                } else {
                    this._leaveSub();
                }
                this.requestRedraw();
            }
        }
        this._ccuState.press = pressDown ? 1 : 0;

        // 3. 4-way Tilt (BMW FrontCCU codes: 1/2=N, 4/5=E, 7/8=S, 10/11=W)
        const tiltDir = (df === 1 || df === 2) ? 'N'
            : (df === 4 || df === 5) ? 'E'
                : (df === 7 || df === 8) ? 'S'
                    : (df === 10 || df === 11) ? 'W' : '';
        if (tiltDir && tiltDir !== this._ccuState.tilt) {
            if (tiltDir === 'W') {
                changed = true;
                if (this.focusZone === 'sub') {
                    // Left tilt in L3 -> return to L2
                    this._leaveSub();
                    this.requestRedraw();
                } else if (this.focusZone === 'content') {
                    // Left tilt in L2 -> return to L1 rail (never exits app!)
                    this.focusZone = 'rail';
                    const ti = TABS.findIndex((x) => x.id === this.tab);
                    this.railIdx = ti >= 0 ? ti : 0;
                    this.requestRedraw();
                } else if (this.focusZone === 'rail') {
                    // Left tilt in L1 stays on L1 rail without exiting app
                    this.requestRedraw();
                }
            } else if (tiltDir === 'E') {
                changed = true;
                if (this.focusZone === 'rail') {
                    // Right tilt on L1 tab -> enter L2 (ignore on Exit button so user must press to confirm)
                    if (this.railIdx < TABS.length) {
                        this._enterContent();
                    }
                    this.requestRedraw();
                } else if (this.focusZone === 'content') {
                    // Right tilt in L2 -> enter L3 sub-item selection
                    this._enterSubOrActivate(cur);
                    this.requestRedraw();
                } else if (this.focusZone === 'sub' && cur) {
                    if (cur.type === 'pills' && cur.options && cur.options.length) {
                        this.subIdx = clamp(this.subIdx + 1, 0, cur.options.length - 1);
                    } else if (cur.type === 'dpad') {
                        this.subIdx = clamp(this.subIdx + 1, 0, 4);
                    } else if (cur.type === 'action2') {
                        this.subIdx = clamp(this.subIdx + 1, 0, 1);
                    } else if (cur.type === 'slider' && cur.enabled) {
                        cur.onStep(clamp(cur.step + 1, 0, cur.maxSteps), { liveOnly: true });
                    }
                    this.requestRedraw();
                }
            } else if (tiltDir === 'N' || tiltDir === 'S') {
                const dir = tiltDir === 'S' ? 1 : -1;
                changed = true;
                if (this.focusZone === 'rail') {
                    this.railIdx = clamp(this.railIdx + dir, 0, TABS.length);
                    if (this.railIdx < TABS.length) {
                        this.tab = TABS[this.railIdx].id;
                        this.focusIdx = 0;
                        this.subIdx = 0;
                        this.scrollY = 0;
                    }
                    this.requestRedraw();
                } else if (this.focusZone === 'content') {
                    this.focusIdx = clamp(this.focusIdx + dir, 0, Math.max(0, items.length - 1));
                    this._scrollToFocus(items.length);
                    this.requestRedraw();
                } else if (this.focusZone === 'sub' && cur && cur.type === 'slider' && cur.enabled) {
                    cur.onStep(clamp(cur.step - dir, 0, cur.maxSteps), { liveOnly: true });
                    this.requestRedraw();
                }
            }
        }
        this._ccuState.tilt = tiltDir;
        if (!changed && fromRenderd !== false && this.gpu && typeof this.gpu.ackInput === 'function') {
            this.gpu.ackInput();
        }
    }

    /* Render offline PNG preview (desktop simulator/tests pass Canvas or canvas factory). */
    renderPreviewPng(CanvasCtor) {
        if (!CanvasCtor) throw new Error('renderPreviewPng requires a Canvas constructor');
        const cv = new CanvasCtor(this.w, this.h);
        this.renderTo(cv);
        return cv.png();
    }
}

module.exports = { StudioUi };
