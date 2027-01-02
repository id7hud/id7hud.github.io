import hashlib, io, json, os, pathlib as pl, shutil, subprocess as sp, sys, tarfile, zipfile

P = pl.Path
ROOT = P(__file__).resolve().parent
OUT = ROOT / 'outputs'
OUT.mkdir(parents=True, exist_ok=True)
UP = ROOT / 'upstream-releases'
DOCS = ROOT / 'docs'
APP = ROOT / 'apps' / 'robertn_waze_cluster'
WOC = ROOT / 'native' / 'waze-on-cluster'
MTIME = 1792281600  # fixed deterministic mtime

GH_OWNER = os.environ.get('G38_GH_OWNER', 'id7hud')
GH_REPO = os.environ.get('G38_GH_REPO', 'id7hud.github.io')
WOC_VER = '0.22.50'
APP_VER = '0.12.61'
CR_VER = '0.11.17'
IG_VER = '1.3.1'
IG_SRC = P(os.environ.get('G38_IG_SRC', str(ROOT.parent / 'upstream-original' / 'idrive7-apps' / 'kit' / 'renderd' / 'inputgate' / 'tool')))

def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()

# 1. Build robertn_waze_cluster@<APP_VER>.src.tgz using official upstream build.js
sp.run(['node', str(APP / 'tools' / 'build.js')], cwd=str(APP), check=True)
src_app_tgz = APP / f'robertn_waze_cluster@{APP_VER}.src.tgz'
assert src_app_tgz.exists(), f'Missing {src_app_tgz}'
app_tgz_bytes = src_app_tgz.read_bytes()
app_tgz_out = OUT / f'robertn_waze_cluster@{APP_VER}.tgz'
app_tgz_out.write_bytes(app_tgz_bytes)

# 2. Rebuild waze-on-cluster@<WOC_VER>.tgz from official 0.21.1 release tarball
new_woc_bin = (ROOT / 'build_target' / 'waze-on-cluster').read_bytes()
new_wocpatch = (ROOT / 'build_target' / 'libwocpatch.so').read_bytes()
new_cid_vision = (ROOT / 'build_target' / 'woc-cid-vision').read_bytes()
new_cid_unit = (WOC / 'systemd' / 'woc-cid-vision.service').read_bytes().replace(b'\r\n', b'\n')
new_patchd = (WOC / 'patch' / 'patchd.js').read_bytes().replace(b'\r\n', b'\n')
new_conf = (WOC / 'waze-on-cluster.conf').read_bytes().replace(b'\r\n', b'\n')

replacements = {
    'files/waze-on-cluster': (new_woc_bin, 0o755),
    'files/libwocpatch.so': (new_wocpatch, 0o755),
    'files/patchd.js': (new_patchd, 0o644),
    'files/waze-on-cluster.conf': (new_conf, 0o644),
}

members = []
comp_json = None
with tarfile.open(UP / 'waze-on-cluster@0.21.17.tgz', 'r:gz') as tf:
    for ti in tf.getmembers():
        if not ti.isfile():
            continue
        data = tf.extractfile(ti).read()
        mode = ti.mode
        if ti.name == 'component.json':
            comp_json = json.loads(data.decode('utf-8'))
            continue
        if ti.name in replacements:
            data, mode = replacements[ti.name]
        members.append((ti.name, data, mode))

# Append our on-demand CID lane vision helper binary and systemd unit
members.append(('files/woc-cid-vision', new_cid_vision, 0o755))
members.append(('units/woc-cid-vision.service', new_cid_unit, 0o644))

assert comp_json is not None, 'component.json missing'
by_name = {name: data for name, data, _ in members}
if not any(isinstance(e, dict) and e.get('path') == 'woc-cid-vision' for e in comp_json.get('files', [])):
    comp_json.setdefault('files', []).append({'path': 'woc-cid-vision', 'mode': '0755'})
if not any(isinstance(e, dict) and e.get('name') == 'woc-cid-vision.service' for e in comp_json.get('units', [])):
    comp_json.setdefault('units', []).append({'name': 'woc-cid-vision.service'})
if not any(isinstance(e, dict) and e.get('unit') == 'woc-cid-vision.service' for e in comp_json.get('enable', [])):
    comp_json.setdefault('enable', []).append({'unit': 'woc-cid-vision.service', 'target': 'multi-user.target'})
if 'woc-cid-vision' not in comp_json.get('recmgr', []):
    comp_json.setdefault('recmgr', []).append('woc-cid-vision')
if 'woc-cid-vision.service' not in comp_json.get('restart', []):
    comp_json.setdefault('restart', []).append('woc-cid-vision.service')
comp_json['version'] = WOC_VER
comp_json['description'] = (
    'Runs the cluster and HUD map in the background with G38 day/night HUD '
    'background removal (anti-aliased v2 + traffic light boost + top/side feathering), '
    'speedometer-right CarPlay turn arrow, swappable HUD guidance bar, '
    'cluster turn card customization, 10-30 fps HUD cap, and smart junction popup.'
)

def update_hashes(section, prefix):
    if section not in comp_json or not isinstance(comp_json[section], list):
        return
    for entry in comp_json[section]:
        if isinstance(entry, dict) and 'path' in entry:
            key = f'{prefix}/{entry["path"]}'
            assert key in by_name, f'Missing member for {section}: {key}'
            entry['sha256'] = sha256_bytes(by_name[key])

update_hashes('files', 'files')
update_hashes('units', 'units')
update_hashes('dropins', 'dropins')
if 'preload' in comp_json and isinstance(comp_json['preload'], dict) and 'path' in comp_json['preload']:
    pk = f'files/{comp_json["preload"]["path"]}'
    if pk in by_name:
        comp_json['preload']['sha256'] = sha256_bytes(by_name[pk])

comp_bytes = (json.dumps(comp_json, indent=2) + '\n').encode('utf-8')
all_woc = [('component.json', comp_bytes, 0o644)] + sorted(members, key=lambda x: x[0])

woc_tgz_out = OUT / f'waze-on-cluster@{WOC_VER}.tgz'
with tarfile.open(woc_tgz_out, 'w:gz', format=tarfile.USTAR_FORMAT) as tf:
    for name, data, mode in all_woc:
        ti = tarfile.TarInfo(name=name)
        ti.size = len(data)
        ti.mode = mode
        ti.uid = ti.gid = 0
        ti.uname = ti.gname = ''
        ti.mtime = MTIME
        tf.addfile(ti, io.BytesIO(data))

# 2b. Build official mgu-inputgate@<IG_VER>.tgz (Controller gate for HmiMain3D / Hmi8)
assert IG_SRC.exists(), f'Missing {IG_SRC}'
ig_comp = json.loads((IG_SRC / 'component.json').read_text(encoding='utf-8'))
ig_comp['version'] = IG_VER
ig_so = (IG_SRC / 'mgu-inputgate.so').read_bytes()
assert ig_so[:4] == b'\x7fELF' and ig_so[4] == 2, 'mgu-inputgate.so must be ELF64'
ig_guard = (IG_SRC / 'guard.sh').read_bytes().replace(b'\r\n', b'\n')
ig_u_guard = (IG_SRC / 'mgu-inputgate-guard.service').read_bytes().replace(b'\r\n', b'\n')
ig_u_check = (IG_SRC / 'mgu-inputgate-check.service').read_bytes().replace(b'\r\n', b'\n')
ig_dropin = (IG_SRC / 'zz-mgu-inputgate.conf').read_bytes().replace(b'\r\n', b'\n')

ig_members = [
    ('files/mgu-inputgate.so', ig_so, 0o755),
    ('files/guard.sh', ig_guard, 0o755),
    ('units/mgu-inputgate-guard.service', ig_u_guard, 0o644),
    ('units/mgu-inputgate-check.service', ig_u_check, 0o644),
    ('dropins/hmi.service.d/zz-mgu-inputgate.conf', ig_dropin, 0o644),
    ('dropins/hmi8.service.d/zz-mgu-inputgate.conf', ig_dropin, 0o644),
]
ig_by_name = {n: d for n, d, _ in ig_members}
for entry in ig_comp.get('files', []):
    if isinstance(entry, dict) and 'path' in entry:
        entry['sha256'] = sha256_bytes(ig_by_name[f'files/{entry["path"]}'])
ig_comp_bytes = (json.dumps(ig_comp, indent=2) + '\n').encode('utf-8')
ig_tgz_out = OUT / f'mgu-inputgate@{IG_VER}.tgz'
with tarfile.open(ig_tgz_out, 'w:gz', format=tarfile.USTAR_FORMAT) as tf:
    for name, data, mode in [('component.json', ig_comp_bytes, 0o644)] + sorted(ig_members, key=lambda x: x[0]):
        ti = tarfile.TarInfo(name=name)
        ti.size = len(data)
        ti.mode = mode
        ti.uid = ti.gid = 0
        ti.uname = ti.gname = ''
        ti.mtime = MTIME
        tf.addfile(ti, io.BytesIO(data))
ig_tgz_bytes = ig_tgz_out.read_bytes()

# 3. Bundle 4-in-1 MGU Store local-import .tgz (dependency order, includes mgu-inputgate!)
cr_tgz_bytes = (UP / f'cluster-render@{CR_VER}.tgz').read_bytes()
woc_tgz_bytes = woc_tgz_out.read_bytes()
bundle_out = OUT / f'G38-IDriveApps-HUD-{WOC_VER}-4in1.tgz'
inner = [
    (f'cluster-render@{CR_VER}.tgz', cr_tgz_bytes),
    (f'mgu-inputgate@{IG_VER}.tgz', ig_tgz_bytes),
    (f'waze-on-cluster@{WOC_VER}.tgz', woc_tgz_bytes),
    (f'robertn_waze_cluster@{APP_VER}.tgz', app_tgz_bytes),
]
with tarfile.open(bundle_out, 'w:gz', format=tarfile.USTAR_FORMAT) as tf:
    for name, data in inner:
        ti = tarfile.TarInfo(name=name)
        ti.size = len(data)
        ti.mode = 0o644
        ti.uid = ti.gid = 0
        ti.uname = ti.gname = ''
        ti.mtime = MTIME
        tf.addfile(ti, io.BytesIO(data))

# 4. Build USB Offline Installer Edition (MGU Store local catalog schema 2 + folder + .zip)
with tarfile.open(fileobj=io.BytesIO(cr_tgz_bytes), mode='r:gz') as ctf:
    cr_comp = json.loads(ctf.extractfile('component.json').read().decode('utf-8'))

icon_path = APP / 'package' / 'rhmiData' / 'variantGroups' / 'Common' / 'images' / 'robertn_waze_cluster_icon.png'
assert icon_path.exists(), f'Missing app icon {icon_path}'
icon_bytes = icon_path.read_bytes()
icon_name = 'robertn_waze_cluster.png'

catalog = {
    'schema': 2,
    'components': [
        {
            'id': 'cluster-render',
            'kind': 'tool',
            'title': cr_comp.get('title', 'Cluster renderer'),
            'description': cr_comp.get('description', 'Draws apps layers on the BMW instrument cluster and HUD.'),
            'version': CR_VER,
            'highest': CR_VER,
            'artifact': {
                'name': f'cluster-render@{CR_VER}.tgz',
                'size': len(cr_tgz_bytes),
                'sha256': sha256_bytes(cr_tgz_bytes),
                'url': f'cluster-render@{CR_VER}.tgz',
            },
            'requires': cr_comp.get('requires', {'mgu-deploy': '0.8.35'}),
            'mguHmi': cr_comp.get('mguHmi', ['ID7', 'ID8']),
            'uninstallable': True,
            'texts': {
                'zh-CN': {
                    'title': '仪表与 HUD 渲染引擎',
                    'description': '在宝马全液晶仪表盘与前挡风玻璃 HUD 上绘制地图和组件图层，统一管理显示槽位与带宽预算。'
                }
            },
        },
        {
            'id': 'mgu-inputgate',
            'kind': 'tool',
            'title': ig_comp.get('title', 'Controller gate'),
            'description': ig_comp.get('description', 'Lets apps exclusively capture the iDrive rotary controller while shown; loads into HMI on next reboot.'),
            'version': IG_VER,
            'highest': IG_VER,
            'artifact': {
                'name': f'mgu-inputgate@{IG_VER}.tgz',
                'size': len(ig_tgz_bytes),
                'sha256': sha256_bytes(ig_tgz_bytes),
                'url': f'mgu-inputgate@{IG_VER}.tgz',
            },
            'requires': {'mgu-deploy': '0.8.35'},
            'mguHmi': ['ID7', 'ID8'],
            'uninstallable': True,
            'texts': {
                'zh-CN': {
                    'title': 'iDrive 旋钮直管拦截模块（防左拨退出）',
                    'description': '让小程序界面独占 iDrive 旋钮（旋转、按下、左右上下拨动均不穿透到底层原厂菜单），彻底解决左拨或旋钮操作退出程序问题；首次安装后重启一次车机生效，自带双次启动安全看门狗。'
                }
            },
        },
        {
            'id': 'waze-on-cluster',
            'kind': 'tool',
            'title': 'ID7 HUD Maps Service',
            'description': 'Background cluster & HUD map renderer for BMW iDrive 7/8 with day/night true-black background removal, 4-edge feathering, 5AU avoidance, on-demand Amap CID lane vision, and 10-30 fps HUD cap.',
            'version': WOC_VER,
            'highest': WOC_VER,
            'artifact': {
                'name': f'waze-on-cluster@{WOC_VER}.tgz',
                'size': len(woc_tgz_bytes),
                'sha256': sha256_bytes(woc_tgz_bytes),
                'url': f'waze-on-cluster@{WOC_VER}.tgz',
            },
            'requires': {'mgu-deploy': '0.8.35', 'cluster-render': CR_VER},
            'mguHmi': comp_json.get('mguHmi', ['ID7', 'ID8']),
            'uninstallable': True,
            'texts': {
                'zh-CN': {
                    'title': 'ID7 HUD 投屏渲染服务',
                    'description': '宝马 iDrive 7 仪表与 HUD 地图后台渲染与去背景服务，内置低优先级按需高德中控车道视觉识别，支持四边羽化、避让 5AU、路口智能弹出及 10–30 fps 帧率可调。'
                }
            },
        },
        {
            'id': 'robertn_waze_cluster',
            'kind': 'app',
            'title': 'ID7 HUD Maps',
            'description': 'BMW iDrive 7/8 cluster & HUD navigation projection control panel with day/night true-black background removal, 4-edge feathering, independent HUD guidance bar, and vector lane arrows.',
            'version': APP_VER,
            'highest': APP_VER,
            'artifact': {
                'name': f'robertn_waze_cluster@{APP_VER}.tgz',
                'size': len(app_tgz_bytes),
                'sha256': sha256_bytes(app_tgz_bytes),
                'url': f'robertn_waze_cluster@{APP_VER}.tgz',
            },
            'icon': icon_name,
            'iconSha256': sha256_bytes(icon_bytes),
            'requires': {'waze-on-cluster': WOC_VER, 'mgu-inputgate': IG_VER},
            'mguHmi': ['ID7', 'ID8'],
            'uninstallable': True,
            'texts': {
                'zh-CN': {
                    'title': 'ID7 HUD 领航投屏',
                    'description': '小白学摄影：370276346 | 宝马 iDrive 7 仪表与 HUD 地图投屏控制面板：支持日夜真黑去背景、四边独立羽化、避让 5AU、独立导航指引条与高德/CarPlay 矢量车道指引、旋钮三级图形菜单。'
                }
            },
        },
    ],
}

usb_dir = OUT / f'G38-IDriveApps-HUD-{WOC_VER}-USB'
if usb_dir.exists():
    shutil.rmtree(usb_dir)
usb_dir.mkdir(parents=True, exist_ok=True)

catalog_bytes = (json.dumps(catalog, ensure_ascii=False, indent=2) + '\n').encode('utf-8')
readme_txt = (
    f"==============================================================\r\n"
    f"  基于 iDrive-Apps 开源版修改 · 宝马 G38 ID7 HUD 导航投屏 U盘安装版\r\n"
    f"  作者标识：小白学摄影：370276346\r\n"
    f"  版本：App v{APP_VER} · waze-on-cluster v{WOC_VER} · mgu-inputgate v{IG_VER} · cluster-render v{CR_VER}\r\n"
    f"==============================================================\r\n\r\n"
    f"【U盘安装步骤（MGU Store 车机本地/USB 离线源）】\r\n"
    f"1. 准备一个 FAT32 或 exFAT 格式的 U 盘。\r\n"
    f"2. 将本目录内的全部文件（catalog.json、4 个 .tgz 安装包、robertn_waze_cluster.png）\r\n"
    f"   完整复制到 U 盘根目录（或 U 盘根目录新建 mgu-store 文件夹内）。\r\n"
    f"3. 插入宝马中控扶手箱/前排杯架处的 USB 数据接口（需支持数据传输的接口）。\r\n"
    f"4. 在车机主界面打开已安装的「MGU Store（应用商店）」。\r\n"
    f"5. 在 MGU Store 内选择从 USB / 本地源安装或更新：\r\n"
    f"   - 系统会自动读取 catalog.json 并按顺序安装全部 4 个组件（含旋钮直管模块 mgu-inputgate）。\r\n"
    f"   - 若手动逐个选择 .tgz 导入，请按顺序：1) cluster-render  2) mgu-inputgate  3) waze-on-cluster  4) robertn_waze_cluster。\r\n"
    f"6. 【重要】首次安装 mgu-inputgate（旋钮防退模块）或首次应用 CarPlay 补丁后，\r\n"
    f"   请重启一次 iDrive 主机（长按音量键 30 秒或锁车休眠后重新启动），重启后旋钮即进入“硬件直管”模式，左拨彻底不再退出程序。\r\n\r\n"
    f"【文件校验（SHA-256）】\r\n"
    f"  cluster-render@{CR_VER}.tgz       : {sha256_bytes(cr_tgz_bytes)}\r\n"
    f"  mgu-inputgate@{IG_VER}.tgz        : {sha256_bytes(ig_tgz_bytes)}\r\n"
    f"  waze-on-cluster@{WOC_VER}.tgz     : {sha256_bytes(woc_tgz_bytes)}\r\n"
    f"  robertn_waze_cluster@{APP_VER}.tgz : {sha256_bytes(app_tgz_bytes)}\r\n"
    f"  robertn_waze_cluster.png          : {sha256_bytes(icon_bytes)}\r\n"
).encode('utf-8')

usb_files = [
    ('catalog.json', catalog_bytes),
    (f'cluster-render@{CR_VER}.tgz', cr_tgz_bytes),
    (f'mgu-inputgate@{IG_VER}.tgz', ig_tgz_bytes),
    (f'waze-on-cluster@{WOC_VER}.tgz', woc_tgz_bytes),
    (f'robertn_waze_cluster@{APP_VER}.tgz', app_tgz_bytes),
    (icon_name, icon_bytes),
    ('U盘安装说明.txt', readme_txt),
]
for fname, fdata in usb_files:
    (usb_dir / fname).write_bytes(fdata)

# 4b. Generate GitHub Pages (docs/) & GitHub Release 'catalog' MGU Store sources
def catalog_with_base_url(base_url):
    c = json.loads(json.dumps(catalog))
    for comp in c['components']:
        comp['artifact']['url'] = f"{base_url}/{comp['artifact']['name']}"
    return (json.dumps(c, ensure_ascii=False, indent=2) + '\n').encode('utf-8')

pages_base = f'https://{GH_OWNER}.github.io' if GH_REPO.lower() == f'{GH_OWNER.lower()}.github.io' else f'https://{GH_OWNER}.github.io/{GH_REPO}'
rel_base = f'https://github.com/{GH_OWNER}/{GH_REPO}/releases/download/catalog'

# Clean stale versioned tarballs in docs/ before writing current ones
for old_tgz in DOCS.glob('*.tgz'):
    old_tgz.unlink()
store_assets = [
    (f'cluster-render@{CR_VER}.tgz', cr_tgz_bytes),
    (f'mgu-inputgate@{IG_VER}.tgz', ig_tgz_bytes),
    (f'waze-on-cluster@{WOC_VER}.tgz', woc_tgz_bytes),
    (f'robertn_waze_cluster@{APP_VER}.tgz', app_tgz_bytes),
    (icon_name, icon_bytes),
]
(DOCS / 'catalog.json').write_bytes(catalog_with_base_url(pages_base))
(DOCS / '.nojekyll').write_bytes(b'')
for fname, fdata in store_assets:
    (DOCS / fname).write_bytes(fdata)

gh_rel_dir = OUT / 'github-release-catalog'
if gh_rel_dir.exists():
    shutil.rmtree(gh_rel_dir)
gh_rel_dir.mkdir(parents=True, exist_ok=True)
(gh_rel_dir / 'catalog.json').write_bytes(catalog_with_base_url(rel_base))
for fname, fdata in store_assets:
    (gh_rel_dir / fname).write_bytes(fdata)

usb_zip_out = OUT / f'G38-IDriveApps-HUD-{WOC_VER}-USB.zip'
with zipfile.ZipFile(usb_zip_out, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
    for fname, fdata in usb_files:
        zi = zipfile.ZipInfo(filename=fname, date_time=(2026, 12, 26, 14, 55, 0))
        zi.compress_type = zipfile.ZIP_DEFLATED
        zf.writestr(zi, fdata)

# 5. Strict round-trip verification of both 3-in-1 bundle and USB installer
with tarfile.open(bundle_out, 'r:gz') as outer:
    names = outer.getnames()
    assert names == [x[0] for x in inner], f'Unexpected outer names: {names}'
    woc_buf = io.BytesIO(outer.extractfile(f'waze-on-cluster@{WOC_VER}.tgz').read())
    with tarfile.open(fileobj=woc_buf, mode='r:gz') as wtf:
        wmap = {m.name: wtf.extractfile(m).read() for m in wtf.getmembers() if m.isfile()}
        cj = json.loads(wmap['component.json'].decode('utf-8'))
        assert cj['version'] == WOC_VER
        for sec, pref in [('files', 'files'), ('units', 'units'), ('dropins', 'dropins')]:
            for e in cj.get(sec, []):
                if isinstance(e, dict) and 'sha256' in e:
                    actual = sha256_bytes(wmap[f'{pref}/{e["path"]}'])
                    assert actual == e['sha256'], f'SHA mismatch on {pref}/{e["path"]}'
        assert wmap['files/waze-on-cluster'][:4] == b'\x7fELF'
        assert wmap['files/woc-cid-vision'][:4] == b'\x7fELF'
        assert b'\r' not in wmap['units/woc-cid-vision.service'], 'woc-cid-vision.service must use LF'
    app_buf = io.BytesIO(outer.extractfile(f'robertn_waze_cluster@{APP_VER}.tgz').read())
    with tarfile.open(fileobj=app_buf, mode='r:gz') as atf:
        amap = {m.name: atf.extractfile(m).read() for m in atf.getmembers() if m.isfile()}
        mj = json.loads(amap['mgu-app.json'].decode('utf-8'))
        assert mj['version'] == APP_VER
        for req_mod in ['src/nav_bridge.js', 'src/studio_ui.js', 'src/mgu_render.js', 'src/bmw_font.js']:
            assert req_mod in mj['modules'], f'Missing {req_mod} in mgu-app.json'
        assert any(k.endswith('cjk_gothic.pack') for k in amap), 'Missing cjk_gothic.pack in app tgz'
        assert any(k.endswith('latin_auto.pack') for k in amap), 'Missing latin_auto.pack in app tgz'
        man_key = next(k for k in amap if k.endswith('/manifest.json') or k == 'manifest.json')
        man = json.loads(amap[man_key].decode('utf-8'))
        assert man['proxies']['de.bmw.infotainment.navigation.guiding.Guidance']['instances'] == ['Main_Instance']
        assert man['proxies']['de.bmw.infotainment.controlelements.FrontCCU']['instances'] == ['1']
        assert 'de.bmw.infotainment.navigation.projectedmodeguiding.ProjectedModeGuiding' not in man['proxies']

    ig_buf = io.BytesIO(outer.extractfile(f'mgu-inputgate@{IG_VER}.tgz').read())
    with tarfile.open(fileobj=ig_buf, mode='r:gz') as itf:
        imap = {m.name: itf.extractfile(m).read() for m in itf.getmembers() if m.isfile()}
        icj = json.loads(imap['component.json'].decode('utf-8'))
        assert icj['id'] == 'mgu-inputgate' and icj['version'] == IG_VER
        assert imap['files/mgu-inputgate.so'][:4] == b'\x7fELF'
        for e in icj['files']:
            assert sha256_bytes(imap[f'files/{e["path"]}']) == e['sha256']
        assert b'\r' not in imap['files/guard.sh'], 'guard.sh must use LF'
        assert 'dropins/hmi.service.d/zz-mgu-inputgate.conf' in imap

with zipfile.ZipFile(usb_zip_out, 'r') as zf:
    znames = zf.namelist()
    assert set(znames) == {x[0] for x in usb_files}, f'Unexpected USB zip entries: {znames}'
    cat = json.loads(zf.read('catalog.json').decode('utf-8'))
    assert cat['schema'] == 2 and len(cat['components']) == 4
    for comp in cat['components']:
        art = comp['artifact']
        raw = zf.read(art['name'])
        assert len(raw) == art['size'] and sha256_bytes(raw) == art['sha256'], f'USB catalog hash mismatch on {art["name"]}'
        if 'icon' in comp:
            ic = zf.read(comp['icon'])
            assert sha256_bytes(ic) == comp['iconSha256'], 'USB catalog icon hash mismatch'

print('=== VERIFIED 4-IN-1 INSTALLER (WITH mgu-inputgate) ===')
print(f'Bundle : {bundle_out}')
print(f'Size   : {bundle_out.stat().st_size} bytes')
print(f'SHA-256: {sha256_bytes(bundle_out.read_bytes())}')
for name, data in inner:
    print(f'  - {name:34s} {len(data):9d} B  sha256={sha256_bytes(data)[:16]}...')
print(f'Standalone inputgate: {ig_tgz_out} ({len(ig_tgz_bytes)} bytes)')
print('=== VERIFIED USB INSTALLER EDITION ===')
print(f'USB ZIP: {usb_zip_out} ({usb_zip_out.stat().st_size} bytes)')
print('=== VERIFIED GITHUB MGU STORE SOURCES ===')
print(f'Pages catalog  : {DOCS / "catalog.json"} -> {pages_base}/catalog.json')
print(f'Release catalog: {gh_rel_dir} -> {rel_base}/catalog.json')
print(f'SHA-256: {sha256_bytes(usb_zip_out.read_bytes())}')
print(f'USB Dir: {usb_dir}')
