'use strict';
/**
 * BMW G38 iDrive 7 HUD & Map Projection Full Software Simulator
 *
 * Drives the REAL robertn_waze_cluster modules (StudioUi, WazeClusterControl,
 * Canvas, bmw_font, i18n) wired to an in-process faithful waze-on-cluster +
 * patchd state machine (including exact map_feeds.cpp junction popup hysteresis
 * and 20s HUD preview countdown).
 *
 * Zero external dependencies. Start with: node simulator/server.js
 */
const http = require('http');
const fs = require('fs');
const path = require('path');

const ROOT = path.resolve(__dirname, '..');
const APP_SRC = path.join(ROOT, 'apps', 'robertn_waze_cluster', 'src');
const PUBLIC_DIR = path.join(__dirname, 'public');
const PORT = Number(process.env.SIM_PORT || 3870);

const i18n = require(path.join(APP_SRC, 'i18n.js'));
i18n.setHmiLanguage('CHINESISCH_SIMPLE');

const {
    WazeClusterControl,
    HUD_DEFAULTS,
    HUD_SLIDERS,
} = require(path.join(APP_SRC, 'waze_cluster_control.js'));
const { StudioUi } = require(path.join(APP_SRC, 'studio_ui.js'));
const { Canvas } = require(path.join(APP_SRC, 'canvas.js'));
const { installStockBmwFonts } = require(path.join(APP_SRC, 'bmw_font.js'));
const fonts = require(path.join(APP_SRC, 'fonts.js'));

installStockBmwFonts(fonts, { log: console });

/* ---- Faithful in-process waze-on-cluster + patchd backend state ---- */
const backend = Object.assign({
    state: 'showing',
    page: 'map — 30 frames/s',
    cluster: 1,
    hud: 1,
    hud_state: 'showing',
    hud_width_pct: 65,
    hud_max_pct: 85,
    hud_standard_pct: 57,
    hud_x: 230,
    hud_y: 0,
    hud_room_x: 160,
    hud_room_y: 120,
    hud_keep_shown: 0,
    hud_popup_active: 1,
    hud_preview: 0,
    turn_card: 'top',
    turn_card_size_pct: 100,
    carplay_card: 0,
    hide_bmw_guidance: 1,
    bmw_route: 0,
}, HUD_DEFAULTS);

const patchBackend = {
    ev: 'status',
    state: 'patched',
    mode: 'avb',
    panel: 'high',
    res: '1088x480',
    carplay_view: { colours: 'auto', same_view: false },
    own_settings: false,
    aa: { state: 'original', densities: [120, 240, 20], dpi: 160, card: 'shown' },
};

const sim = {
    scene: 'day_amap',       // day_amap | day_city | night_amap | custom
    distanceM: 113,          // 0..1000 m to next turn
    maneuver: 'u_turn',      // right | left | straight | u_turn
    road: '进入 金谷北路',
    lanes: 'S|U*|LU*',
    arrival: '14:25',
    remaining: '18 分钟',
    remainingDist: '12.6 km',
    speedKmh: 58,
    navActive: true,
    autoDrive: false,
    lang: 'zh',
    classicUi: false,
    appExited: false,
    hudPopupActive: true,
    hudPopupHoldUntil: 0,
    hudPreviewUntil: 0,
    profileOwn: false,
    ccuKnob: 0,
    frameSeq: 1,
    ipcLog: [],
};

function logIpc(target, msg) {
    const ts = new Date().toTimeString().slice(0, 8);
    sim.ipcLog.unshift({ ts, target, msg });
    if (sim.ipcLog.length > 35) sim.ipcLog.length = 35;
}

function clamp(v, lo, hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

/* Exact port of MapFeeds::update_hud_popup() hysteresis from native/waze-on-cluster/src/map_feeds.cpp */
function updateHudPopup(nowMs) {
    if (backend.hud_preview && nowMs >= sim.hudPreviewUntil) {
        backend.hud_preview = 0;
        sim.hudPreviewUntil = 0;
    }
    const previewOn = backend.hud_preview === 1;
    let allowed = true;
    if (backend.hud_map_mode === 0) {
        allowed = true;
        sim.hudPopupActive = false;
    } else if (backend.hud_map_mode === 2) {
        allowed = previewOn;
        sim.hudPopupActive = previewOn;
    } else {
        if (previewOn) {
            sim.hudPopupActive = true;
        } else {
            const dm = sim.distanceM;
            const trig = backend.hud_trigger_m;
            const hyst = Math.min(100, Math.max(30, Math.floor(trig / 4)));
            if (dm >= 0 && dm <= trig) {
                sim.hudPopupActive = true;
                sim.hudPopupHoldUntil = nowMs + 2500;
            } else if (sim.hudPopupActive) {
                if (dm >= 0 && dm <= trig + hyst) {
                    sim.hudPopupHoldUntil = nowMs + 2500;
                } else if (nowMs >= sim.hudPopupHoldUntil) {
                    sim.hudPopupActive = false;
                }
            }
        }
        allowed = sim.hudPopupActive;
    }
    backend.hud_popup_active = allowed ? 1 : 0;
    const navOk = !backend.hud_nav_only || sim.navActive || previewOn;
    backend.hud_state = !backend.hud ? 'off' : (!navOk ? 'nav_wait' : (allowed ? 'showing' : 'waiting'));
}

/* ---- Wire REAL WazeClusterControl & StudioUi ---- */
const ctrl = new WazeClusterControl({ log: { info() {}, warn() {} } });
ctrl.render.link = 'up';
ctrl.render.connected = () => true;
ctrl.patch.link = 'up';
ctrl.patch.connected = () => true;
ctrl.setWriteTarget(() => ({ scope: sim.profileOwn ? 'profile' : 'shared' }), () => true, () => false);

function pushBackendStatus() {
    updateHudPopup(Date.now());
    ctrl._onRender(Object.assign({ ev: 'status' }, backend));
    ctrl._onPatch(Object.assign({}, patchBackend));
    markDirty();
}

ctrl.render.send = (msg) => {
    logIpc('waze-on-cluster', msg);
    const cmd = msg && msg.cmd;
    const num = (k) => (msg[k] !== undefined ? Number(msg[k]) : undefined);
    if (cmd === 'cluster' && msg.on !== undefined) {
        backend.cluster = Number(msg.on) ? 1 : 0;
    } else if (cmd === 'hud') {
        if (msg.on !== undefined) backend.hud = Number(msg.on) ? 1 : 0;
        if (msg.hud_nav_only !== undefined) backend.hud_nav_only = num('hud_nav_only') ? 1 : 0;
        const clampHudYForBounds = (targetY) => {
            let mapTop = clamp(backend.hud_ceil_y != null ? backend.hud_ceil_y : 80, 0, 240);
            const floorReserve = clamp(backend.hud_floor_y != null ? backend.hud_floor_y : 90, 0, 200);
            const mapBottom = 480 - floorReserve;
            if (mapTop + 120 > mapBottom) mapTop = Math.max(0, mapBottom - 120);
            const bandH = mapBottom - mapTop;
            const wpct = backend.hud_width_pct > 0 ? backend.hud_width_pct : 57;
            const fw = Math.round(800 * Math.min(85, wpct) / 100);
            const fh = Math.min(bandH, Math.round(fw * 480 / 1088));
            const baseY = clamp(Math.floor((480 - fh) / 2), mapTop, mapBottom - fh);
            const minOffY = mapTop - baseY;
            const maxOffY = Math.max(0, (mapBottom - fh) - baseY);
            return clamp(targetY, minOffY, maxOffY);
        };
        if (msg.hud_width_pct !== undefined) {
            backend.hud_width_pct = clamp(num('hud_width_pct'), 0, 100);
            backend.hud_y = clampHudYForBounds(backend.hud_y);
        }
        if (msg.hud_x !== undefined) backend.hud_x = clamp(num('hud_x'), -400, 400);
        if (msg.hud_ceil_y !== undefined) {
            backend.hud_ceil_y = clamp(num('hud_ceil_y'), 0, 240);
            backend.hud_y = clampHudYForBounds(backend.hud_y);
        }
        if (msg.hud_floor_y !== undefined) {
            backend.hud_floor_y = clamp(num('hud_floor_y'), 0, 200);
            backend.hud_y = clampHudYForBounds(backend.hud_y);
        }
        if (msg.hud_y !== undefined) backend.hud_y = clampHudYForBounds(num('hud_y'));
        if (msg.hud_keep_shown !== undefined) backend.hud_keep_shown = num('hud_keep_shown') ? 1 : 0;
        if (msg.hud_map_mode !== undefined) backend.hud_map_mode = clamp(num('hud_map_mode'), 0, 2);
        if (msg.hud_trigger_m !== undefined) backend.hud_trigger_m = clamp(num('hud_trigger_m'), 50, 2000);
        if (msg.hud_zoom !== undefined) backend.hud_zoom = num('hud_zoom') ? 1 : 0;
        if (msg.hud_zoom_pct !== undefined) backend.hud_zoom_pct = clamp(num('hud_zoom_pct'), 110, 220);
        if (msg.hud_crop_left !== undefined) backend.hud_crop_left = clamp(num('hud_crop_left'), 0, 45);
        if (msg.hud_crop_right !== undefined) backend.hud_crop_right = clamp(num('hud_crop_right'), 0, 45);
        if (msg.hud_fps !== undefined) backend.hud_fps = clamp(num('hud_fps'), 5, 30);
        if (msg.hud_card !== undefined) backend.hud_card = num('hud_card') ? 1 : 0;
        if (msg.hud_show_arrow !== undefined) backend.hud_show_arrow = num('hud_show_arrow') ? 1 : 0;
        if (msg.hud_show_road !== undefined) backend.hud_show_road = num('hud_show_road') ? 1 : 0;
        if (msg.hud_show_eta !== undefined) backend.hud_show_eta = num('hud_show_eta') ? 1 : 0;
        if (msg.hud_show_lanes !== undefined) backend.hud_show_lanes = num('hud_show_lanes') ? 1 : 0;
        if (msg.hud_lanes_anchor !== undefined) backend.hud_lanes_anchor = num('hud_lanes_anchor') ? 1 : 0;
        if (msg.hud_lanes_style !== undefined) backend.hud_lanes_style = num('hud_lanes_style') ? 1 : 0;
        if (msg.hud_card_plate !== undefined) backend.hud_card_plate = num('hud_card_plate') ? 1 : 0;
        if (msg.hud_card_size !== undefined) backend.hud_card_size = clamp(num('hud_card_size'), 75, 150);
        if (msg.hud_card_x !== undefined) backend.hud_card_x = clamp(num('hud_card_x'), -400, 400);
        if (msg.hud_card_y !== undefined) backend.hud_card_y = clamp(num('hud_card_y'), -240, 480);
        if (msg.hud_card_swap !== undefined) backend.hud_card_swap = num('hud_card_swap') ? 1 : 0;
        if (msg.hud_arrow_size !== undefined) backend.hud_arrow_size = clamp(num('hud_arrow_size'), 75, 200);
        if (msg.hud_arrow_x !== undefined) backend.hud_arrow_x = clamp(num('hud_arrow_x'), -400, 560);
        if (msg.hud_arrow_y !== undefined) backend.hud_arrow_y = clamp(num('hud_arrow_y'), -240, 480);
        if (msg.hud_road_size !== undefined) backend.hud_road_size = clamp(num('hud_road_size'), 75, 150);
        if (msg.hud_road_x !== undefined) backend.hud_road_x = clamp(num('hud_road_x'), -480, 480);
        if (msg.hud_road_y !== undefined) backend.hud_road_y = clamp(num('hud_road_y'), -240, 480);
        if (msg.hud_eta_size !== undefined) backend.hud_eta_size = clamp(num('hud_eta_size'), 75, 150);
        if (msg.hud_eta_x !== undefined) backend.hud_eta_x = clamp(num('hud_eta_x'), -640, 480);
        if (msg.hud_eta_y !== undefined) backend.hud_eta_y = clamp(num('hud_eta_y'), -240, 480);
        if (msg.hud_arrow_col !== undefined) backend.hud_arrow_col = clamp(num('hud_arrow_col'), 0, 5);
        if (msg.hud_text_col !== undefined) backend.hud_text_col = clamp(num('hud_text_col'), 0, 5);
        if (msg.hud_speed_arrow !== undefined) backend.hud_speed_arrow = num('hud_speed_arrow') ? 1 : 0;
        if (msg.hud_speed_arrow_size !== undefined) backend.hud_speed_arrow_size = clamp(num('hud_speed_arrow_size'), 60, 160);
        if (msg.hud_speed_arrow_x !== undefined) backend.hud_speed_arrow_x = clamp(num('hud_speed_arrow_x'), -400, 400);
        if (msg.hud_speed_arrow_y !== undefined) backend.hud_speed_arrow_y = clamp(num('hud_speed_arrow_y'), -420, 420);
        if (msg.turn_card_alpha !== undefined) backend.turn_card_alpha = clamp(num('turn_card_alpha'), 0, 100);
        if (msg.turn_card_arrow_col !== undefined) backend.turn_card_arrow_col = clamp(num('turn_card_arrow_col'), 0, 5);
        if (msg.turn_card_text_col !== undefined) backend.turn_card_text_col = clamp(num('turn_card_text_col'), 0, 5);
        if (msg.turn_card_top_x !== undefined) backend.turn_card_top_x = clamp(num('turn_card_top_x'), -320, 320);
        if (msg.turn_card_top_y !== undefined) backend.turn_card_top_y = clamp(num('turn_card_top_y'), -160, 240);
        if (msg.turn_card_bot_x !== undefined) backend.turn_card_bot_x = clamp(num('turn_card_bot_x'), -320, 320);
        if (msg.turn_card_bot_y !== undefined) backend.turn_card_bot_y = clamp(num('turn_card_bot_y'), -240, 160);
        if (msg.hud_bg_mode !== undefined) backend.hud_bg_mode = clamp(num('hud_bg_mode'), 0, 2);
        if (msg.hud_bg_fade !== undefined) backend.hud_bg_fade = clamp(num('hud_bg_fade'), 0, 100);
        if (msg.hud_bg_cut !== undefined) backend.hud_bg_cut = clamp(num('hud_bg_cut'), 120, 245);
        if (msg.hud_bg_detail !== undefined) backend.hud_bg_detail = clamp(num('hud_bg_detail'), 0, 100);
        if (msg.hud_bg_green !== undefined) backend.hud_bg_green = clamp(num('hud_bg_green'), 0, 100);
        if (msg.hud_bg_warm !== undefined) backend.hud_bg_warm = clamp(num('hud_bg_warm'), 0, 100);
        if (msg.hud_bg_gain !== undefined) backend.hud_bg_gain = clamp(num('hud_bg_gain'), 70, 140);
        if (msg.hud_bg_top !== undefined) backend.hud_bg_top = clamp(num('hud_bg_top'), 0, 120);
        if (msg.hud_bg_bottom !== undefined) backend.hud_bg_bottom = clamp(num('hud_bg_bottom'), 0, 120);
        if (msg.hud_bg_left !== undefined) backend.hud_bg_left = clamp(num('hud_bg_left'), 0, 120);
        if (msg.hud_bg_right !== undefined) backend.hud_bg_right = clamp(num('hud_bg_right'), 0, 120);
        if (msg.hud_bg_side !== undefined) backend.hud_bg_left = backend.hud_bg_right = clamp(num('hud_bg_side'), 0, 120);
    } else if (cmd === 'hud_preview') {
        const want = msg.on === '1' || msg.on === 1;
        backend.hud_preview = want ? 1 : 0;
        sim.hudPreviewUntil = want ? Date.now() + 20000 : 0;
    } else if (cmd === 'guide' && msg.hide !== undefined) {
        backend.hide_bmw_guidance = Number(msg.hide) ? 1 : 0;
    } else if (cmd === 'turn_card' && msg.mode) {
        backend.turn_card = msg.mode === 'phone' ? 'off' : msg.mode;
        backend.carplay_card = msg.mode === 'phone' ? 1 : 0;
    } else if (cmd === 'turn_card_size' && msg.pct !== undefined) {
        backend.turn_card_size_pct = clamp(num('pct'), 75, 150);
    }
    setImmediate(pushBackendStatus);
    return true;
};

ctrl.patch.send = (msg) => {
    logIpc('patchd', msg);
    const cmd = msg && msg.cmd;
    if (cmd === 'carplay-view') {
        if (msg.colours) patchBackend.carplay_view.colours = msg.colours;
        if (msg.same_view !== undefined) patchBackend.carplay_view.same_view = !!msg.same_view;
        setImmediate(() => {
            ctrl._onPatch({ ev: 'carplay-view-reply', ok: true, carplay_view: patchBackend.carplay_view });
            pushBackendStatus();
        });
        return true;
    }
    if (cmd && /^(cluster|hud|hud-size|hud-pos|hud-keep-shown|hud-config)$/.test(cmd)) {
        setImmediate(() => {
            ctrl._onPatch({ ev: `${cmd}-reply`, ok: true });
            pushBackendStatus();
        });
    }
    return true;
};

const fakeProfiles = {
    canChooseOwn: () => true,
    ownShown: () => sim.profileOwn,
    get own() { return sim.profileOwn; },
    setOwn(v) {
        sim.profileOwn = !!v;
        patchBackend.own_settings = sim.profileOwn;
        logIpc('profile_sync', { own_settings: sim.profileOwn });
        pushBackendStatus();
    },
};

const studio = new StudioUi({
    appId: 'robertn_waze_cluster',
    control: ctrl,
    profiles: fakeProfiles,
    gpu: null,
    log: { info() {}, warn(m) { console.warn('[studio]', m); } },
    isZh: () => sim.lang === 'zh',
    onOpenLogs: () => {
        logIpc('rhmi', { openState: 'ST_OnlineApps_WazeClusterLogs' });
        sim.classicUi = true;
        markDirty();
    },
    onClassic: () => {
        sim.classicUi = true;
        markDirty();
    },
    onExit: () => {
        logIpc('oap', { action: 'exit_app', reason: 'double_west_tilt' });
        sim.appExited = true;
        markDirty();
    },
});
studio.shown = true;

let cachedPng = null;
let cachedSeq = -1;
const sseClients = new Set();

function markDirty() {
    sim.frameSeq++;
    broadcastState();
}

function getCidPng() {
    if (cachedPng && cachedSeq === sim.frameSeq) return cachedPng;
    cachedPng = studio.renderPreviewPng(Canvas);
    cachedSeq = sim.frameSeq;
    return cachedPng;
}

function getPublicState() {
    const now = Date.now();
    updateHudPopup(now);
    const previewRemainSec = backend.hud_preview ? Math.max(0, Math.ceil((sim.hudPreviewUntil - now) / 1000)) : 0;
    return {
        simVersion: '0.22.40',
        backend,
        patch: patchBackend,
        studio: {
            tab: studio.tab,
            focusZone: studio.focusZone,
            railIdx: studio.railIdx,
            focusIdx: studio.focusIdx,
            subIdx: studio.subIdx,
            editingSlider: studio.editingSlider,
            w: studio.w,
            h: studio.h,
        },
        sim: {
            scene: sim.scene,
            distanceM: sim.distanceM,
            maneuver: sim.maneuver,
            road: sim.road,
            lanes: sim.lanes,
            arrival: sim.arrival,
            remaining: sim.remaining,
            remainingDist: sim.remainingDist,
            speedKmh: sim.speedKmh,
            navActive: sim.navActive,
            autoDrive: sim.autoDrive,
            lang: sim.lang,
            classicUi: sim.classicUi,
            appExited: sim.appExited,
            hudPopupActive: backend.hud_popup_active === 1,
            previewRemainSec,
            profileOwn: sim.profileOwn,
            frameSeq: sim.frameSeq,
            ipcLog: sim.ipcLog.slice(0, 15),
        },
    };
}

function broadcastState() {
    if (!sseClients.size) return;
    const payload = `data: ${JSON.stringify(getPublicState())}\n\n`;
    sseClients.forEach((res) => {
        try { res.write(payload); } catch (e) { sseClients.delete(res); }
    });
}

// Initial push & periodic timer for auto-drive + 20s preview + 2.5s post-turn hold
pushBackendStatus();
const tickTimer = setInterval(() => {
    const now = Date.now();
    const prevPopup = backend.hud_popup_active;
    const prevPreview = backend.hud_preview;
    let changed = false;
    if (sim.autoDrive) {
        sim.distanceM -= 18;
        if (sim.distanceM < 0) {
            sim.distanceM = 780;
            const roads = ['进入 金谷北路', '中山大道', '长安街', '深南大道', '建国路高架'];
            const mans = ['u_turn', 'right', 'left', 'straight', 'right'];
            const laneList = ['S|U*|LU*', 'L|S|S|SR*', 'LU*|L*|S|S|R', 'L|S*|S*|R', 'L|S|SR*|R*'];
            const idx = (roads.indexOf(sim.road) + 1) % roads.length;
            sim.road = roads[idx];
            sim.maneuver = mans[idx % mans.length];
            sim.lanes = laneList[idx % laneList.length];
        }
        changed = true;
    }
    updateHudPopup(now);
    if (prevPopup !== backend.hud_popup_active || prevPreview !== backend.hud_preview || backend.hud_preview) {
        ctrl._onRender(Object.assign({ ev: 'status' }, backend));
        changed = true;
    }
    if (changed) markDirty();
}, 400);
if (tickTimer.unref) tickTimer.unref();

/* ---- HTTP server ---- */
function readBody(req) {
    return new Promise((resolve) => {
        let data = '';
        req.on('data', (c) => { data += c; if (data.length > 1e6) req.destroy(); });
        req.on('end', () => {
            try { resolve(data ? JSON.parse(data) : {}); } catch (e) { resolve({}); }
        });
    });
}

function sendJson(res, obj, code) {
    const body = JSON.stringify(obj);
    res.writeHead(code || 200, {
        'Content-Type': 'application/json; charset=utf-8',
        'Cache-Control': 'no-store',
    });
    res.end(body);
}

const server = http.createServer(async (req, res) => {
    const u = new URL(req.url, `http://127.0.0.1:${PORT}`);
    if (req.method === 'GET' && (u.pathname === '/' || u.pathname === '/index.html')) {
        const html = fs.readFileSync(path.join(PUBLIC_DIR, 'index.html'));
        res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Cache-Control': 'no-store' });
        res.end(html);
        return;
    }
    if (req.method === 'GET' && u.pathname === '/api/state') {
        sendJson(res, getPublicState());
        return;
    }
    if (req.method === 'GET' && u.pathname === '/api/cid.png') {
        const png = getCidPng();
        res.writeHead(200, {
            'Content-Type': 'image/png',
            'Cache-Control': 'no-store',
            'Content-Length': png.length,
        });
        res.end(png);
        return;
    }
    if (req.method === 'GET' && u.pathname === '/api/events') {
        res.writeHead(200, {
            'Content-Type': 'text/event-stream',
            'Cache-Control': 'no-cache',
            'Connection': 'keep-alive',
        });
        res.write(`data: ${JSON.stringify(getPublicState())}\n\n`);
        sseClients.add(res);
        req.on('close', () => sseClients.delete(res));
        return;
    }
    if (req.method === 'POST' && u.pathname === '/api/touch') {
        const b = await readBody(req);
        const phase = b.phase;
        const x = Number(b.x) || 0;
        const y = Number(b.y) || 0;
        // Ensure hit boxes are populated for current state before handling touch
        getCidPng();
        studio._onTouch(phase, x, y);
        markDirty();
        sendJson(res, { ok: true, frameSeq: sim.frameSeq });
        return;
    }
    if (req.method === 'POST' && u.pathname === '/api/ccu') {
        const b = await readBody(req);
        getCidPng();
        if (b.action === 'cw') {
            sim.ccuKnob = (sim.ccuKnob + 1) & 0xffff;
            studio._onCcu({ knob: sim.ccuKnob, press: 0, tilt: 0 });
        } else if (b.action === 'ccw') {
            sim.ccuKnob = (sim.ccuKnob + 65535) & 0xffff;
            studio._onCcu({ knob: sim.ccuKnob, press: 0, tilt: 0 });
        } else if (b.action === 'press') {
            studio._onCcu({ knob: sim.ccuKnob, press: 1, tilt: 0 });
            studio._onCcu({ knob: sim.ccuKnob, press: 0, tilt: 0 });
        } else if (b.action === 'north') {
            studio._onCcu({ knob: sim.ccuKnob, press: 0, tilt: 1 });
            studio._onCcu({ knob: sim.ccuKnob, press: 0, tilt: 0 });
        } else if (b.action === 'south') {
            studio._onCcu({ knob: sim.ccuKnob, press: 0, tilt: 7 });
            studio._onCcu({ knob: sim.ccuKnob, press: 0, tilt: 0 });
        } else if (b.action === 'east') {
            studio._onCcu({ knob: sim.ccuKnob, press: 0, tilt: 4 });
            studio._onCcu({ knob: sim.ccuKnob, press: 0, tilt: 0 });
        } else if (b.action === 'west') {
            studio._onCcu({ knob: sim.ccuKnob, press: 0, tilt: 10 });
            studio._onCcu({ knob: sim.ccuKnob, press: 0, tilt: 0 });
        }
        markDirty();
        sendJson(res, { ok: true, frameSeq: sim.frameSeq });
        return;
    }
    if (req.method === 'POST' && u.pathname === '/api/sim') {
        const b = await readBody(req);
        if (typeof b.scene === 'string') sim.scene = b.scene;
        if (typeof b.distanceM === 'number') sim.distanceM = clamp(Math.round(b.distanceM), 0, 1000);
        if (typeof b.maneuver === 'string') sim.maneuver = b.maneuver;
        if (typeof b.road === 'string') sim.road = b.road.slice(0, 24);
        if (typeof b.lanes === 'string') sim.lanes = b.lanes.slice(0, 48);
        if (typeof b.autoDrive === 'boolean') sim.autoDrive = b.autoDrive;
        if (typeof b.navActive === 'boolean') sim.navActive = b.navActive;
        if (typeof b.classicUi === 'boolean') {
            sim.classicUi = b.classicUi;
            if (!b.classicUi) studio.classicOverride = false;
        }
        if (b.reenterApp === true) {
            sim.appExited = false;
            studio.shown = true;
            studio.focusZone = 'rail';
            studio.subIdx = 0;
            markDirty();
        }
        if (b.lang === 'zh' || b.lang === 'en') {
            sim.lang = b.lang;
            i18n.setHmiLanguage(b.lang === 'zh' ? 'CHINESISCH_SIMPLE' : 'ENGLISCH_UK');
        }
        if (b.rhmiAction) {
            const a = b.rhmiAction;
            if (a.type === 'showOn') ctrl.showOn(a.value);
            else if (a.type === 'hudMapMode') ctrl.setHudMapMode(a.value);
            else if (a.type === 'hudTrigger') ctrl.setHudTriggerM(Number(a.value));
            else if (a.type === 'hudBgMode') ctrl.setHudBgMode(a.value);
            else if (a.type === 'slider') ctrl.setHudSliderStep(a.key, Number(a.step));
            else if (a.type === 'hudSize') ctrl.setHudSizeStep(Number(a.step));
            else if (a.type === 'toggleZoom') ctrl.toggleHudZoom();
            else if (a.type === 'toggleCard') ctrl.toggleHudCard();
            else if (a.type === 'toggleCardPlate') ctrl.toggleHudCardPlate();
            else if (a.type === 'togglePreview') ctrl.toggleHudPreview();
            else if (a.type === 'moveHud') a.dir === 'centre' ? ctrl.centreHud() : ctrl.moveHud(a.dir);
            else if (a.type === 'moveCard') a.dir === 'centre' ? ctrl.centreHudCard() : ctrl.moveHudCard(a.dir);
            else if (a.type === 'reset') ctrl.resetHudDefaults();
        }
        pushBackendStatus();
        sendJson(res, getPublicState());
        return;
    }
    res.writeHead(404);
    res.end('Not found');
});

server.listen(PORT, '127.0.0.1', () => {
    console.log(`=== BMW G38 iDrive 7 HUD & Maps Full Simulator ===`);
    console.log(`URL: http://127.0.0.1:${PORT}`);
    console.log(`Press Ctrl+C to stop.`);
});
