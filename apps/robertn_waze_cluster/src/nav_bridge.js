// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * nav_bridge - background BMW SOME/IP Guidance reader.
 * Runs from app start (page visible or not), forwarding remaining trip distance
 * to waze-on-cluster via {"cmd":"hud_extra"}.
 * Non-fatal when the proxy is absent on the head unit.
 */
'use strict';

const net = require('net');
const { RENDER_PATH } = require('./waze_cluster_control.js');

const GUIDANCE_IFACE = 'de.bmw.infotainment.navigation.guiding.Guidance';
const RETRY_MS = 15000;
const SHORT_HOLD_MS = 300;

function enumName(v) {
    if (v == null) return '';
    if (typeof v === 'string') return v.toUpperCase();
    if (typeof v === 'object') {
        if (typeof v.name === 'string') return v.name.toUpperCase();
        if (typeof v.value === 'string') return v.value.toUpperCase();
    }
    return '';
}

function formatDistanceObj(fd) {
    if (!fd || typeof fd !== 'object') return '';
    if (typeof fd.distance === 'string' && fd.distance.trim()) {
        const u = enumName(fd.unit);
        const unitStr = /KILOMET|KM/.test(u) ? ' km' : /MILE|MI/.test(u) ? ' mi' : /FEET|FT/.test(u) ? ' ft' : /YARD|YD/.test(u) ? ' yd' : /MET/.test(u) ? ' m' : '';
        return fd.distance.trim() + unitStr;
    }
    const raw = typeof fd.rawDistance === 'number' && Number.isFinite(fd.rawDistance) ? fd.rawDistance : null;
    if (raw !== null && raw >= 0 && raw < 1e7) {
        if (raw >= 1000) return `${(raw / 1000).toFixed(raw >= 100000 ? 0 : 1)} km`;
        return `${Math.round(raw)} m`;
    }
    return '';
}

function extractRemainingDist(info) {
    if (!info || typeof info !== 'object') return '';
    if (info.formattedDistance) {
        const s = formatDistanceObj(info.formattedDistance);
        if (s) return s;
    }
    if (info.distanceToDestination && typeof info.distanceToDestination === 'object') {
        const s = formatDistanceObj(info.distanceToDestination);
        if (s) return s;
    }
    if (typeof info.distanceToDestination === 'number' && Number.isFinite(info.distanceToDestination) && info.distanceToDestination >= 0 && info.distanceToDestination < 1e7) {
        const m = info.distanceToDestination;
        return m >= 1000 ? `${(m / 1000).toFixed(m >= 100000 ? 0 : 1)} km` : `${Math.round(m)} m`;
    }
    return '';
}

function extractRemainingTime(info) {
    if (!info || typeof info !== 'object') return '';
    const sec = typeof info.travelTime === 'number' && Number.isFinite(info.travelTime) ? info.travelTime
        : typeof info.remainingTime === 'number' && Number.isFinite(info.remainingTime) ? info.remainingTime
            : typeof info.timeToDestination === 'number' && Number.isFinite(info.timeToDestination) ? info.timeToDestination : 0;
    if (sec <= 0 || sec > 4 * 24 * 3600) return '';
    const mins = Math.max(1, Math.round(sec / 60));
    if (mins < 60) return `${mins} 分钟`;
    const h = Math.floor(mins / 60);
    const m = mins % 60;
    return m === 0 ? `${h} 小时` : `${h} 小时 ${m} 分钟`;
}

function extractLaneSpec(raw) {
    if (!raw || typeof raw !== 'object') return '';
    const arr = Array.isArray(raw) ? raw
        : Array.isArray(raw.lanes) ? raw.lanes
            : Array.isArray(raw.laneInfo) ? raw.laneInfo
                : Array.isArray(raw.laneElements) ? raw.laneElements
                    : Array.isArray(raw.laneGuidance) ? raw.laneGuidance
                        : Array.isArray(raw.laneList) ? raw.laneList : null;
    if (!arr || !arr.length) return '';
    const tokens = [];
    for (let i = 0; i < arr.length && tokens.length < 7; i++) {
        const ln = arr[i];
        if (!ln || typeof ln !== 'object') continue;
        const dirs = [];
        const addDir = (d) => {
            if (typeof d === 'number' && Number.isFinite(d)) {
                const c = (d <= -150 || d >= 150) ? 'U' : d <= -30 ? 'L' : d >= 30 ? 'R' : 'S';
                if (!dirs.includes(c)) dirs.push(c);
                return;
            }
            const s = enumName(d);
            if (/UTURN|U_TURN/.test(s) && !dirs.includes('U')) dirs.push('U');
            else if (/LEFT/.test(s) && !dirs.includes('L')) dirs.push('L');
            else if (/RIGHT/.test(s) && !dirs.includes('R')) dirs.push('R');
            else if (/STRAIGHT|AHEAD|THROUGH/.test(s) && !dirs.includes('S')) dirs.push('S');
        };
        const dirList = Array.isArray(ln.directions) ? ln.directions
            : Array.isArray(ln.arrows) ? ln.arrows
                : Array.isArray(ln.angles) ? ln.angles
                    : Array.isArray(ln.laneAngles) ? ln.laneAngles
                        : ln.direction !== undefined ? [ln.direction]
                            : ln.laneDirection !== undefined ? [ln.laneDirection] : [];
        dirList.forEach(addDir);
        if (!dirs.length) continue;
        const recStr = enumName(ln.recommendation || ln.status || ln.validity || ln.laneStatus);
        const active = ln.recommended === true || ln.isRecommended === true || ln.highlighted === true ||
            ln.status === 1 || ln.status === 2 || ln.laneStatus === 1 || ln.laneStatus === 2 ||
            /RECOMMEND|VALID|ACTIVE|PREFERRED|OPTIMAL|GOOD/.test(recStr);
        tokens.push(dirs.join('') + (active ? '*' : ''));
    }
    return tokens.join('|');
}

class NavBridge {
    constructor(options) {
        const o = options || {};
        this._builders = o.someipBuilders || null;
        this._control = o.control || null;
        this._log = o.log || { info() {}, warn() {} };
        this._renderPath = o.renderPath || RENDER_PATH;
        this._started = false;
        this._stopped = false;
        this._remDist = '';
        this._remTime = '';
        this._lanes = '';
        this._sentKey = '';
        this._guiding = true;
        this._timers = [];
    }

    start() {
        if (this._started || !this._builders || typeof this._builders.buildTypedProxy !== 'function') return;
        this._started = true;
        this._connectProxy(GUIDANCE_IFACE, 'Main_Instance', (proxy) => {
            try {
                const keys = Object.keys(proxy).filter((k) => proxy[k] && typeof proxy[k].subscribe === 'function');
                this._log.info(`nav_bridge: Guidance subscribable attrs: ${keys.join(', ')}`);
                const laneKeys = keys.filter((k) => /lane/i.test(k));
                let loggedLaneSample = 0;
                laneKeys.forEach((lk) => {
                    this._sub(proxy, lk, (v) => {
                        if (v && loggedLaneSample < 4) {
                            loggedLaneSample++;
                            try {
                                this._log.info(`nav_bridge: ${lk} sample #${loggedLaneSample}: ${JSON.stringify(v).slice(0, 360)}`);
                            } catch (e) {}
                        }
                        const l = this._guiding ? extractLaneSpec(v) : '';
                        if (l !== this._lanes) {
                            this._lanes = l;
                            this._push();
                        }
                    });
                });
            } catch (e) {}
            this._sub(proxy, 'guidanceState', (v) => {
                const st = enumName(v);
                const inactive = v === 0 || st === 'INACTIVE' || st === 'OFF' || st === 'NONE';
                this._guiding = !inactive;
                if (inactive) {
                    this._remDist = '';
                    this._remTime = '';
                    this._lanes = '';
                    this._push();
                }
            });
            this._sub(proxy, 'finalDestinationInfo', (v) => {
                const d = extractRemainingDist(v);
                const tm = extractRemainingTime(v);
                if (d || tm || !this._guiding) {
                    this._remDist = this._guiding ? d : '';
                    this._remTime = this._guiding ? tm : '';
                    this._push();
                }
            });
            this._sub(proxy, 'nextDestinationInfo', (v) => {
                if ((!this._remDist || !this._remTime) && this._guiding) {
                    const d = extractRemainingDist(v);
                    const tm = extractRemainingTime(v);
                    if ((!this._remDist && d) || (!this._remTime && tm)) {
                        if (!this._remDist && d) this._remDist = d;
                        if (!this._remTime && tm) this._remTime = tm;
                        this._push();
                    }
                }
            });
        });
    }

    stop() {
        this._stopped = true;
        this._timers.forEach((tm) => clearTimeout(tm));
        this._timers = [];
    }

    _connectProxy(iface, instance, onReady) {
        if (this._stopped) return;
        let proxy = null;
        Promise.resolve()
            .then(() => this._builders.buildTypedProxy(iface, instance))
            .then((p) => { proxy = p; return proxy.init(); })
            .then(() => proxy.waitUntilAvailable())
            .then(() => {
                if (this._stopped) return;
                this._log.info(`nav_bridge: connected ${iface}`);
                onReady(proxy);
            })
            .catch(() => {
                if (this._stopped) return;
                const tm = setTimeout(() => this._connectProxy(iface, instance, onReady), RETRY_MS);
                if (tm.unref) tm.unref();
                this._timers.push(tm);
            });
    }

    _sub(proxy, field, cb) {
        const attr = proxy && proxy[field];
        if (!attr) return;
        if (typeof attr.subscribe === 'function') {
            Promise.resolve(attr.subscribe((v) => { try { cb(v); } catch (e) {} })).catch(() => {});
        }
        if (typeof attr.getValue === 'function') {
            Promise.resolve(attr.getValue()).then((v) => { try { cb(v); } catch (e) {} }).catch(() => {});
        }
    }

    _push() {
        if (this._stopped) return;
        const key = `${this._remDist}|${this._remTime}|${this._lanes}`;
        if (key === this._sentKey) return;
        this._sentKey = key;
        const msg = { cmd: 'hud_extra', rem_dist: this._remDist, rem_time: this._remTime, lanes: this._lanes };
        if (this._control && this._control.render && this._control.render.connected()) {
            this._control.render.send(msg);
            return;
        }
        try {
            const s = net.connect(this._renderPath);
            s.on('connect', () => {
                s.write(JSON.stringify(msg) + '\n');
                const tm = setTimeout(() => { try { s.end(); } catch (e) {} }, SHORT_HOLD_MS);
                if (tm.unref) tm.unref();
            });
            s.on('error', () => {});
        } catch (e) {}
    }
}

module.exports = { NavBridge, extractRemainingDist, extractRemainingTime, extractLaneSpec };
