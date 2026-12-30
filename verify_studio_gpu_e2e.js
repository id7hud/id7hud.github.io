'use strict';
/**
 * End-to-end verification of robertn_waze_cluster 0.12.4:
 * 1. Real MguRenderClient binary protocol <-> mock mgu-render/1 server
 * 2. Real GpuRecorder + GpuAtlasCache across all 5 StudioUi tabs
 * 3. Touch drag slider + BMW FrontCCU rotary wraparound + tilt E/W + press
 * 4. Full WazeClusterApp OnlineApp startup lifecycle (verifying initialized() resolves cleanly)
 */
const assert = require('assert');
const net = require('net');
const os = require('os');
const path = require('path');
const EventEmitter = require('events');
const Module = require('module');

const APP_SRC = path.join(__dirname, 'apps', 'robertn_waze_cluster', 'src');

const { MguRenderClient, M, X, E, CAPS } = require(path.join(APP_SRC, 'mgu_render.js'));
const { StudioUi } = require(path.join(APP_SRC, 'studio_ui.js'));
const { WazeClusterControl } = require(path.join(APP_SRC, 'waze_cluster_control.js'));

function makeMsg(type, payload) {
    const len = payload ? payload.length : 0;
    const pad = (4 - (len & 3)) & 3;
    const b = Buffer.alloc(8 + len + pad);
    b.writeUInt32LE(type, 0);
    b.writeUInt32LE(len + pad, 4);
    if (len) payload.copy(b, 8);
    return b;
}

function makeXReady() {
    const p = Buffer.alloc(52);
    p.writeUInt32LE(1, 0); // version
    p.writeUInt32LE(3, 4); // layer | embed
    p.writeUInt32LE(CAPS.touch | CAPS.controller | CAPS.frontGate, 8);
    // embedBox
    p.writeInt32LE(124, 12); p.writeInt32LE(82, 16); p.writeInt32LE(1600, 20); p.writeInt32LE(520, 24);
    // appArea
    p.writeInt32LE(108, 28); p.writeInt32LE(82, 32); p.writeInt32LE(1812, 36); p.writeInt32LE(638, 40);
    p.writeUInt32LE(0, 44);
    p.writeUInt32LE(60000, 48);
    return makeMsg(X.READY, p);
}

function makeEReady() {
    const p = Buffer.alloc(12);
    p.writeUInt32LE(1, 0);
    p.writeUInt32LE(1920, 4);
    p.writeUInt32LE(720, 8);
    return makeMsg(E.READY, p);
}

async function testMguRenderAndStudio() {
    const pipePath = process.platform === 'win32'
        ? `\\\\.\\pipe\\g38_mgu_render_test_${process.pid}_${Date.now()}`
        : path.join(os.tmpdir(), `g38_mgu_render_test_${process.pid}.sock`);

    const received = {
        hello: null,
        places: [],
        shows: [],
        claims: [],
        grabs: [],
        atlases: [],
        frames: [],
        modes: [],
    };

    const server = net.createServer((sock) => {
        let buf = Buffer.alloc(0);
        sock.on('data', (chunk) => {
            buf = Buffer.concat([buf, chunk]);
            while (buf.length >= 8) {
                const type = buf.readUInt32LE(0);
                const len = buf.readUInt32LE(4);
                if (buf.length < 8 + len) break;
                const payload = buf.slice(8, 8 + len);
                buf = buf.slice(8 + len);
                if (type === M.HELLO) {
                    received.hello = payload.toString('utf8').replace(/\0+$/, '');
                    sock.write(makeXReady());
                    sock.write(makeEReady());
                } else if (type === X.MODE) {
                    received.modes.push(payload.readUInt32LE(0));
                } else if (type === M.PLACE) {
                    received.places.push({
                        x: payload.readInt32LE(0), y: payload.readInt32LE(4),
                        w: payload.readInt32LE(8), h: payload.readInt32LE(12),
                    });
                } else if (type === M.SHOW) {
                    received.shows.push(payload.readUInt32LE(0));
                } else if (type === M.CLAIM) {
                    received.claims.push(payload.readUInt32LE(0));
                } else if (type === X.GRAB) {
                    received.grabs.push(payload.readUInt32LE(0));
                } else if (type === M.ATLAS) {
                    received.atlases.push({
                        id: payload.readUInt32LE(0),
                        w: payload.readUInt32LE(4),
                        h: payload.readUInt32LE(8),
                        bytes: payload.length - 12,
                    });
                } else if (type === M.FRAME) {
                    received.frames.push(payload.length / 4);
                }
            }
        });
    });

    await new Promise((resolve) => server.listen(pipePath, resolve));

    const ctrl = new WazeClusterControl({ log: { info() {}, warn() {} } });
    // Simulate connected render + patchd state
    const sentRender = [];
    const sentPatch = [];
    ctrl.render.connected = () => true;
    ctrl.render.link = 'up';
    ctrl.render.send = (m) => { sentRender.push(m); return true; };
    ctrl.patch.connected = () => true;
    ctrl.patch.link = 'up';
    ctrl.patch.send = (m) => { sentPatch.push(m); return true; };
    ctrl.setWriteTarget(() => ({ scope: 'shared' }), () => true, () => false);
    ctrl._onRender({
        ev: 'status',
        state: 'showing',
        cluster: 1,
        hud: 1,
        hud_disabled: false,
        hud_keep: false,
        hud_map_mode: 1,
        hud_trigger_m: 350,
        hud_fps: 10,
        hud_zoom: 1,
        hud_zoom_pct: 150,
        hud_crop_left: 24,
        hud_ceil_y: 80,
        hud_floor_y: 120,
        hud_card: 1,
        hud_show_arrow: 1,
        hud_show_road: 1,
        hud_show_eta: 1,
        hud_card_plate: 0,
        hud_card_size: 100,
        hud_card_x: 0,
        hud_card_y: 0,
        hud_card_swap: 0,
        hud_arrow_size: 115,
        hud_arrow_x: 0,
        hud_arrow_y: 0,
        hud_road_size: 100,
        hud_road_x: 0,
        hud_road_y: 0,
        hud_eta_size: 100,
        hud_eta_x: 0,
        hud_eta_y: 0,
        hud_arrow_col: 0,
        hud_text_col: 0,
        turn_card: 'top',
        turn_card_size_pct: 100,
        turn_card_alpha: 82,
        turn_card_arrow_col: 0,
        turn_card_text_col: 0,
        turn_card_top_x: 0,
        turn_card_top_y: 0,
        turn_card_bot_x: 0,
        turn_card_bot_y: 0,
        hud_bg_mode: 1,
        hud_bg_fade: 100,
        hud_bg_top: 14,
        hud_bg_cut: 233,
        hud_bg_detail: 65,
        hud_bg_green: 100,
        hud_bg_warm: 96,
        hud_bg_gain: 105,
        hud_width_pct: 57,
        hud_x: 0,
        hud_y: 0,
        hud_preview: 0,
    });

    const gpuLog = { info() {}, warn(m) { throw new Error('Unexpected warn: ' + m); }, error(m) { throw new Error('Unexpected err: ' + m); }, debug() {} };
    const gpu = new MguRenderClient('robertn_waze_cluster', gpuLog, { socket: pipePath, mode: 'layer' });

    const studio = new StudioUi({
        appId: 'robertn_waze_cluster',
        gpu,
        control: ctrl,
        profiles: { canChooseOwn: () => true, ownShown: () => false, setOwn() {} },
        log: { info() {}, warn(m) { throw new Error('Studio warn: ' + m); } },
        isZh: () => true,
        onOpenLogs() {},
        onClassic() {},
    });

    studio.start();
    studio.setHostVisible(true);

    // Wait for socket handshake + 220ms show delay + first GPU frame
    await new Promise((r) => setTimeout(r, 450));

    assert(received.hello && received.hello.startsWith('robertn_waze_cluster\0proto=mgu-render/1'),
        'M.HELLO must send appId string + proto=mgu-render/1, got: ' + JSON.stringify(received.hello));
    assert(received.places.length >= 1, 'M.PLACE must be sent');
    assert.strictEqual(received.places[0].w, 1812);
    assert.strictEqual(received.places[0].h, 638);
    assert(received.atlases.length >= 1, 'M.ATLAS must be uploaded for Chinese/Latin glyphs');
    assert(received.frames.length >= 1 && received.frames[0] > 50, 'M.FRAME must contain non-empty GPU words');
    assert(received.shows.includes(1), 'M.SHOW(1) must be sent');
    assert(received.grabs.includes(1), 'X.GRAB(1) must be sent');

    // Exercise ALL 6 tabs through GpuRecorder + MguRenderClient (force=true bypasses VSync wait)
    const tabs = ['overview', 'cluster_card', 'hud_map', 'hud_bg', 'hud_card', 'system'];
    for (const tb of tabs) {
        studio.tab = tb;
        studio.focusIdx = 0;
        studio.scrollY = 0;
        studio.flush(true);
    }
    await new Promise((r) => setTimeout(r, 80));
    assert(received.frames.length >= 7, `Expected >=7 frames across all tabs, got ${received.frames.length}`);

    // Exercise Level-1 rail rotary knob selection -> press to enter Level-2 -> WEST back to Level-1!
    studio.tab = 'hud_bg';
    studio.focusZone = 'rail';
    studio.railIdx = 3; // overview=0, cluster_card=1, hud_map=2, hud_bg=3, hud_card=4, system=5
    studio.focusIdx = 0;
    studio._onCcu({ knob: 65535, press: 0, tilt: 0 });
    studio._onCcu({ knob: 0, press: 0, tilt: 0 }); // +1 wrap in Level-1 rail -> hud_card (index 4)
    assert.strictEqual(studio.focusZone, 'rail');
    assert.strictEqual(studio.railIdx, 4, 'Knob 65535->0 in rail must rotate to railIdx=4 (hud_card)');
    assert.strictEqual(studio.tab, 'hud_card', 'Rotating Level-1 rail must switch active tab to hud_card');
    studio._onCcu({ knob: 0, press: 1, tilt: 0 }); // press enters Level-2 content
    studio._onCcu({ knob: 0, press: 0, tilt: 0 });
    assert.strictEqual(studio.focusZone, 'content', 'Pressing in Level-1 rail must enter Level-2 content');
    studio._onCcu({ knob: 1, press: 0, tilt: 0 }); // +1 in Level-2 content
    assert.strictEqual(studio.focusIdx, 1, 'Rotating in Level-2 content must advance focusIdx to 1');
    studio._onCcu({ knob: 1, press: 0, tilt: 10 }); // WEST returns to Level-1 rail
    studio._onCcu({ knob: 1, press: 0, tilt: 0 });
    assert.strictEqual(studio.focusZone, 'rail', 'WEST tilt in Level-2 must return to Level-1 rail');
    studio._onCcu({ knob: 0, press: 0, tilt: 0 }); // -1 back to hud_bg (index 3)
    assert.strictEqual(studio.tab, 'hud_bg', 'Rotating CCW in Level-1 rail must switch back to hud_bg');
    studio._onCcu({ knob: 0, press: 15, tilt: 15 }); // no-controller sentinel ignored
    assert.strictEqual(studio.tab, 'hud_bg');

    // Verify cluster card alpha + top/bottom offsets + HUD swap + HUD ETA offset controls!
    sentRender.length = 0;
    ctrl.setTurnCardAlphaStep(10); // 50%
    ctrl.moveTurnCardTop('right');
    ctrl.moveTurnCardBot('up');
    ctrl.toggleHudCardSwap();
    ctrl.setHudSliderStep('hud_arrow_size', 15); // 150%
    ctrl.moveHudArrow('up');
    ctrl.setHudSliderStep('hud_road_size', 8); // 115%
    ctrl.moveHudRoad('right');
    ctrl.setHudSliderStep('hud_eta_size', 4); // 95%
    ctrl.moveHudEta('left');
    ctrl.setHudSliderStep('hud_ceil_y', 10); // 100 px
    ctrl.setHudSliderStep('hud_crop_right', 6); // 18%
    ctrl.setHudSliderStep('hud_bg_bottom', 6); // 24 px
    await new Promise((r) => setTimeout(r, 30));
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_ceil_y === '100'), 'hud_ceil_y=100 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_crop_right === '18'), 'hud_crop_right=18 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_bg_bottom === '24'), 'hud_bg_bottom=24 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.turn_card_alpha === '50'), 'turn_card_alpha=50 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.turn_card_top_x === '10'), 'turn_card_top_x=10 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.turn_card_bot_y === '-10'), 'turn_card_bot_y=-10 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_card_swap === '1'), 'hud_card_swap=1 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_arrow_size === '150'), 'hud_arrow_size=150 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_arrow_y === '-10'), 'hud_arrow_y=-10 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_road_size === '115'), 'hud_road_size=115 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_road_x === '10'), 'hud_road_x=10 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_eta_size === '95'), 'hud_eta_size=95 must be sent');
    ctrl.setHudCardPreset('oem_plus');
    await new Promise((r) => setTimeout(r, 30));
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_show_arrow === '0' && m.hud_show_road === '0' && m.hud_show_eta === '1'), 'oem_plus preset must disable arrow+road and keep ETA');
    ctrl.setTurnCardArrowColor(3); // Amber
    ctrl.setTurnCardTextColor(1);  // Ice Blue
    ctrl.setHudArrowColor(2);      // Green
    ctrl.setHudTextColor(4);       // Yellow
    ctrl.setHudSliderStep('hud_zoom_pct', 7); // 180%
    ctrl.setHudFps(15);
    ctrl.setHudCardPreset('full');
    await new Promise((r) => setTimeout(r, 30));
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_zoom_pct === '180'), 'hud_zoom_pct=180 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_fps === '15'), 'hud_fps=15 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.turn_card_arrow_col === '3'), 'turn_card_arrow_col=3 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.turn_card_text_col === '1'), 'turn_card_text_col=1 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_arrow_col === '2'), 'hud_arrow_col=2 must be sent');
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_text_col === '4'), 'hud_text_col=4 must be sent');

    // Exercise L2 -> L3 sub-item selection on pills (hud_map -> hud_map_mode idx 0) & dpad (hud_pos idx 3)
    studio.tab = 'hud_map';
    studio.focusZone = 'content';
    studio.focusIdx = 0; // hud_map_mode pills: always(0), junction(1), card_only(2)
    sentRender.length = 0;
    studio._onCcu({ knob: 0, press: 1, tilt: 0 }); // press enters L3 sub-item selection
    studio._onCcu({ knob: 0, press: 0, tilt: 0 });
    assert.strictEqual(studio.focusZone, 'sub', 'Pressing pills row in L2 must enter L3 sub');
    assert.strictEqual(studio.subIdx, 1, 'Initial subIdx must match active option (junction=1)');
    studio._onCcu({ knob: 1, press: 0, tilt: 0 }); // rotate CW -> card_only (subIdx=2)
    assert.strictEqual(studio.subIdx, 2, 'Rotating CW in L3 pills must move subIdx to 2');
    studio._onCcu({ knob: 1, press: 1, tilt: 0 }); // press confirms card_only & returns to L2
    studio._onCcu({ knob: 1, press: 0, tilt: 0 });
    assert.strictEqual(studio.focusZone, 'content', 'Confirming pills sub-item must return to L2 content');
    await new Promise((r) => setTimeout(r, 20));
    assert(sentRender.some((m) => m.cmd === 'hud' && m.hud_map_mode === '2'), 'Confirming subIdx=2 must apply hud_map_mode=2');

    // Exercise L2 -> L3 dpad: press enters L3, rotate picks direction, press moves, West exits L3 -> L2
    studio.focusIdx = 3; // hud_pos dpad
    sentRender.length = 0;
    studio._onCcu({ knob: 1, press: 1, tilt: 0 }); // enter L3 dpad
    studio._onCcu({ knob: 1, press: 0, tilt: 0 });
    assert.strictEqual(studio.focusZone, 'sub', 'Pressing dpad row in L2 must enter L3 sub');
    assert.strictEqual(studio.subIdx, 0, 'Initial dpad subIdx=0 (left)');
    studio._onCcu({ knob: 2, press: 0, tilt: 0 }); // rotate CW -> right (subIdx=1)
    assert.strictEqual(studio.subIdx, 1, 'Rotating CW in L3 dpad selects right (1)');
    studio._onCcu({ knob: 2, press: 1, tilt: 0 }); // press moves right, stays in L3
    studio._onCcu({ knob: 2, press: 0, tilt: 0 });
    assert.strictEqual(studio.focusZone, 'sub', 'Pressing dpad sub-item stays in L3 for repeated nudging');
    studio._onCcu({ knob: 2, press: 0, tilt: 10 }); // West tilt exits L3 -> L2
    studio._onCcu({ knob: 2, press: 0, tilt: 0 });
    assert.strictEqual(studio.focusZone, 'content', 'West tilt in L3 must return to L2 content');

    // Exercise touch drag on a slider in hud_bg: liveOnly during drag -> 0 patchd writes until up!
    await new Promise((r) => setTimeout(r, 20)); // drain prior dpad microtask
    studio.tab = 'hud_bg';
    studio.flush(true);
    sentRender.length = 0;
    sentPatch.length = 0;
    const sliderHit = studio._hits.find((h) => h.slider);
    assert(sliderHit, 'hud_bg must expose interactive slider hit regions');
    studio._onTouch('down', sliderHit.x + 20, sliderHit.y + 10);
    await new Promise((r) => setTimeout(r, 60));
    studio._onTouch('move', sliderHit.x + Math.round(sliderHit.w * 0.5), sliderHit.y + 10);
    await new Promise((r) => setTimeout(r, 20));
    assert.strictEqual(sentPatch.length, 0, 'Dragging slider must NOT write to patchd Flash while moving!');
    assert(sentRender.length >= 1, 'Dragging slider must send live updates to waze-on-cluster');
    studio._onTouch('up', sliderHit.x + sliderHit.w - 10, sliderHit.y + 10);
    await new Promise((r) => setTimeout(r, 30));
    assert(sentPatch.length === 1 && sentPatch[0].cmd === 'hud-config', `Release must flush exactly 1 Flash write to patchd, got ${JSON.stringify(sentPatch)}`);

    // Exercise cold-start (disconnected / null renderStatus & patchStatus) across ALL 5 tabs
    const coldCtrl = new WazeClusterControl({ log: { info() {}, warn() {} } });
    const coldStudio = new StudioUi({
        appId: 'robertn_waze_cluster',
        gpu: null,
        control: coldCtrl,
        profiles: null,
        log: { info() {}, warn() {} },
        isZh: () => true,
    });
    for (const tb of tabs) {
        coldStudio.tab = tb;
        coldStudio._rec.reset();
        coldStudio.renderTo(coldStudio._rec);
        const r = coldStudio._rec.finish();
        assert(r.words.length > 50, `Cold-start tab ${tb} must render cleanly`);
    }

    // Verify touch hit handlers on pills/dpad/action never throw (regression for removed _clearExitArm)
    studio.tab = 'hud_map';
    studio.flush(true);
    const pillHits = studio._hits.filter((h) => !h.slider && h.x > 340 && h.x < 1300);
    assert(pillHits.length >= 3, 'hud_map tab must expose touch hit regions');
    pillHits[0].fn(pillHits[0].x + 5, pillHits[0].y + 5);

    // Test BMW SOME/IP FrontCCU direct fallback (when info.controller === false!)
    let frontSubCb = null;
    const fakeSomeip = {
        buildTypedProxy: (iface, inst) => {
            assert.strictEqual(iface, 'de.bmw.infotainment.controlelements.FrontCCU');
            assert.strictEqual(inst, '1');
            return Promise.resolve({
                init: () => Promise.resolve(),
                waitUntilAvailable: () => Promise.resolve(),
                statusRotaryEncoderState: {
                    subscribe: (cb) => { frontSubCb = cb; return Promise.resolve(); },
                },
            });
        },
    };
    let exitedCount = 0;
    const ccuStudio = new StudioUi({
        appId: 'robertn_waze_cluster',
        gpu: null,
        control: ctrl,
        profiles: null,
        someipBuilders: fakeSomeip,
        log: { info() {}, warn() {} },
        isZh: () => true,
        onExit: () => { exitedCount++; },
    });
    ccuStudio.shown = true;
    ccuStudio._startFrontCcuBridge();
    await new Promise((r) => setTimeout(r, 30));
    assert(typeof frontSubCb === 'function', 'FrontCCU SOME/IP bridge must subscribe to statusRotaryEncoderState');
    // Baseline packet (starts on overview idx 0 in L1 rail)
    frontSubCb({ frontRotaryEncoderOperation: 100, frontRotaryEncoderPushButton: 'KEINE_BETAETIGUNG', frontRotaryEncoderDeflection: 'KEINE_BETAETIGUNG' });
    // Rotate CW in Level-1 rail (overview idx 0 -> cluster_card idx 1)
    frontSubCb({ frontRotaryEncoderOperation: 101, frontRotaryEncoderPushButton: 'KEINE_BETAETIGUNG', frontRotaryEncoderDeflection: 'KEINE_BETAETIGUNG' });
    assert.strictEqual(ccuStudio.tab, 'cluster_card', 'FrontCCU CW rotation must switch Level-1 tab to cluster_card');
    // Right tilt (OST) -> enter Level-2 content
    frontSubCb({ frontRotaryEncoderOperation: 101, frontRotaryEncoderPushButton: 'KEINE_BETAETIGUNG', frontRotaryEncoderDeflection: 'OST_KURZ_GEDRUECKT' });
    frontSubCb({ frontRotaryEncoderOperation: 101, frontRotaryEncoderPushButton: 'KEINE_BETAETIGUNG', frontRotaryEncoderDeflection: 'KEINE_BETAETIGUNG' });
    assert.strictEqual(ccuStudio.focusZone, 'content', 'FrontCCU East tilt in L1 must enter L2 content');
    // Rotate CCW at focusIdx 0 stays in L2 (never jumps back to L1 on rotation!)
    frontSubCb({ frontRotaryEncoderOperation: 100, frontRotaryEncoderPushButton: 'KEINE_BETAETIGUNG', frontRotaryEncoderDeflection: 'KEINE_BETAETIGUNG' });
    assert.strictEqual(ccuStudio.focusZone, 'content', 'CCW rotation at top of L2 must stay in L2 content');
    // West tilt once in L2 -> returns to L1 rail (does NOT exit!)
    frontSubCb({ frontRotaryEncoderOperation: 100, frontRotaryEncoderPushButton: 'KEINE_BETAETIGUNG', frontRotaryEncoderDeflection: 'WEST_KURZ_GEDRUECKT' });
    frontSubCb({ frontRotaryEncoderOperation: 100, frontRotaryEncoderPushButton: 'KEINE_BETAETIGUNG', frontRotaryEncoderDeflection: 'KEINE_BETAETIGUNG' });
    assert.strictEqual(ccuStudio.focusZone, 'rail', 'West tilt in L2 must return to L1 rail');
    assert.strictEqual(exitedCount, 0, 'West tilt in L2 must NOT exit app');
    // Repeated West tilt in L1 stays in L1 rail and NEVER exits app!
    frontSubCb({ frontRotaryEncoderOperation: 100, frontRotaryEncoderPushButton: 'KEINE_BETAETIGUNG', frontRotaryEncoderDeflection: 'WEST_KURZ_GEDRUECKT' });
    frontSubCb({ frontRotaryEncoderOperation: 100, frontRotaryEncoderPushButton: 'KEINE_BETAETIGUNG', frontRotaryEncoderDeflection: 'KEINE_BETAETIGUNG' });
    assert.strictEqual(ccuStudio.focusZone, 'rail', 'West tilt in L1 must stay on L1 rail');
    assert.strictEqual(exitedCount, 0, 'Repeated West tilt in L1 must NEVER exit app');
    // Rotate CW down to bottom Exit button (railIdx === 6) and press -> exits app cleanly!
    for (let k = 1; k <= 6; k++) {
        frontSubCb({ frontRotaryEncoderOperation: 100 + k, frontRotaryEncoderPushButton: 'KEINE_BETAETIGUNG', frontRotaryEncoderDeflection: 'KEINE_BETAETIGUNG' });
    }
    assert.strictEqual(ccuStudio.railIdx, 6, 'Rotating CW to bottom of L1 rail must focus Exit button (idx 6)');
    frontSubCb({ frontRotaryEncoderOperation: 106, frontRotaryEncoderPushButton: 'DREHGEBER_KURZ_GEDRUECKT', frontRotaryEncoderDeflection: 'KEINE_BETAETIGUNG' });
    frontSubCb({ frontRotaryEncoderOperation: 106, frontRotaryEncoderPushButton: 'KEINE_BETAETIGUNG', frontRotaryEncoderDeflection: 'KEINE_BETAETIGUNG' });
    assert.strictEqual(exitedCount, 1, 'Pressing bottom Exit button must exit app cleanly');

    studio.stop();
    await new Promise((r) => server.close(r));
    console.log(`PASS 1: MguRenderClient + GpuRecorder + StudioUi + FrontCCU SOME/IP E2E (${received.frames.length} GPU frames, ${received.atlases.length} glyph atlases, cold-start 5/5 tabs OK, HELLO="${received.hello.replace('\0', '\\0')}")`);
}

async function testOnlineAppLifecycle() {
    // Mock oap-sdk modules and load robertn_waze_cluster.js to verify full startup never hangs/throws
    const origResolve = Module._resolveFilename;
    let initCalled = false;
    let activeCalled = false;
    let mappedEntry = false;
    let openedEntry = false;
    const errors = [];

    const openedStates = [];
    const closedStates = [];
    let appInstance = null;

    class FakeComp extends EventEmitter {
        constructor(name, id) { super(); this._name = name; this._id = id; }
        getId() { return this._id; }
        setValue() { return Promise.resolve(); }
        setStepValue() { return Promise.resolve(); }
        setEnabled() { return Promise.resolve(); }
        setVisible() { return Promise.resolve(); }
        setProperty() { return Promise.resolve(); }
    }
    class FakeState extends EventEmitter {
        updateResources() { return Promise.resolve(); }
    }
    class FakeRhmi extends EventEmitter {
        constructor() {
            super();
            this._map = new Map();
            this._nextId = 100;
        }
        getByName(name) {
            if (!this._map.has(name)) {
                this._map.set(name, name.startsWith('ST_') ? new FakeState() : new FakeComp(name, this._nextId++));
            }
            return this._map.get(name);
        }
        mapEntryState() { mappedEntry = true; return Promise.resolve(); }
        openEntryState() { openedEntry = true; return Promise.resolve(); }
        openState(st) {
            openedStates.push(st);
            if (st === 'ST_OnlineApps_WazeClusterHud') {
                setTimeout(() => {
                    this.getByName('ST_OnlineApps_WazeCluster').emit('visible', { visible: false });
                    this.getByName('ST_OnlineApps_WazeClusterHud').emit('visible', { visible: true });
                }, 15);
            }
            return Promise.resolve();
        }
        closeState(st) {
            closedStates.push(st);
            if (st === 'ST_OnlineApps_WazeClusterHud') {
                setTimeout(() => {
                    this.getByName('ST_OnlineApps_WazeClusterHud').emit('visible', { visible: false });
                    this.getByName('ST_OnlineApps_WazeCluster').emit('visible', { visible: true });
                }, 10);
            } else if (st === 'ST_OnlineApps_WazeCluster') {
                setTimeout(() => {
                    this.getByName('ST_OnlineApps_WazeCluster').emit('visible', { visible: false });
                    this.emit('applicationStackChanged', { OTHER_APP: true });
                }, 10);
            }
            return Promise.resolve();
        }
        getResourceBundle() { return { createResourceHandles: () => Promise.resolve(), destroyResourceHandles: () => Promise.resolve() }; }
        flush() { return Promise.resolve(); }
    }
    class FakeOnlineApp extends EventEmitter {
        constructor() {
            super();
            appInstance = this;
            this._packageJson = { version: '0.12.23' };
            this.rhmiApplication = new FakeRhmi();
            this.appDescription = { application: { entryPoints: [{ uuid: 'ep-uuid-1', name: 'Main' }] } };
            this.startReason = 'ENTRY_POINT';
            this._initialized = false;
            this._appStatusService = {};
        }
        getAppId() { return 'robertn_waze_cluster'; }
        getEntryPoints() {
            return [{
                getDescription: () => ({ uuid: 'ep-uuid-1', name: 'Main' }),
                init: () => Promise.resolve(),
                setAvailability: () => Promise.resolve(),
            }];
        }
        getLastExecutedEntryPointUuid() { return 'ep-uuid-1'; }
        registerActive() { activeCalled = true; return Promise.resolve(); }
        registerInactive() { return Promise.resolve(); }
        registerHmiVisible() { return Promise.resolve(); }
        unregisterHmiVisible() { return Promise.resolve(); }
        initialized() { initCalled = true; this._initialized = true; return Promise.resolve(); }
        destroyBundles() { return Promise.resolve(); }
        start() {
            setImmediate(() => this.emit('initialized'));
            return Promise.resolve();
        }
    }

    const fakeSdk = {
        'oap-sdk/src/core/OnlineApp.js': FakeOnlineApp,
        'oap-sdk/src/logging/logging': {
            getSDKLogger: () => ({
                info() {},
                warn() {},
                error(m) { errors.push(m); },
                debug() {},
            }),
        },
        'oap-sdk/src/someip/someipBuilders': {
            buildTypedProxy: () => Promise.reject(new Error('no someip in host test')),
        },
    };

    const origLoad = Module._load;
    Module._load = function (request, parent, isMain) {
        if (Object.prototype.hasOwnProperty.call(fakeSdk, request)) {
            return fakeSdk[request];
        }
        return origLoad.apply(this, arguments);
    };

    try {
        require(path.join(APP_SRC, 'robertn_waze_cluster.js'));
        await new Promise((r) => setTimeout(r, 350));

        // Simulate StudioUi shown + clicking dedicated "退出程序" button -> calls closeState(ST_OnlineApps_WazeCluster) cleanly!
        assert(appInstance && appInstance._studio, 'WazeClusterApp must create _studio');
        appInstance._studio.shown = true;
        appInstance._studio._onShownChange(true, { controller: true });
        await new Promise((r) => setTimeout(r, 80));
        assert.strictEqual(appInstance._studio.shown, true, 'StudioUi must stay shown');
        appInstance._studio._exitApp();
        await new Promise((r) => setTimeout(r, 80));
        assert(closedStates.includes('ST_OnlineApps_WazeCluster'), 'Exit button must closeState(ST_OnlineApps_WazeCluster)');
        assert.strictEqual(appInstance._visible, false, 'Exit button must leave app hidden');
        assert.strictEqual(appInstance._studio.shown, false, 'Exit button must keep StudioUi hidden');
    } finally {
        Module._load = origLoad;
        Module._resolveFilename = origResolve;
    }

    assert.strictEqual(errors.length, 0, 'OnlineApp startup had errors: ' + errors.join('; '));
    assert.strictEqual(initCalled, true, 'this.initialized() MUST be called');
    assert.strictEqual(activeCalled, true, 'this.registerActive() MUST be called on foreground start');
    assert.strictEqual(mappedEntry, true, 'mapEntryState MUST be called');
    assert.strictEqual(openedEntry, true, 'openEntryState MUST be called');
    console.log('PASS 2: Full WazeClusterApp OnlineApp startup + clean closeState Exit verified with 0 errors');
}

(async () => {
    await testMguRenderAndStudio();
    await testOnlineAppLifecycle();
    process.exit(0);
})().catch((err) => {
    console.error('FAIL:', err && err.stack || err);
    process.exit(1);
});
