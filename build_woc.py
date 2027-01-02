import os, re, sys, subprocess as sp, pathlib as pl

P = pl.Path
ROOT = P(__file__).resolve().parent
WOC = ROOT / 'native' / 'waze-on-cluster'
CR = ROOT / 'native' / 'cluster-render'
BUILD = ROOT / 'build_target'
SYSROOT = P(os.environ.get('G38_SYSROOT', str(ROOT / 'sysroot_bionic')))
BUILD.mkdir(parents=True, exist_ok=True)

elf_utils = os.environ.get('G38_ELF_UTILS', '')
if elf_utils and P(elf_utils).exists():
    sys.path.insert(0, elf_utils)
    os.environ['PYTHONPATH'] = elf_utils + (os.pathsep + os.environ['PYTHONPATH'] if os.environ.get('PYTHONPATH') else '')

zig = os.environ.get('G38_ZIG', 'zig')
target = ['-target', 'x86_64-linux-gnu.2.27', '-mcpu=baseline']

assert (SYSROOT / 'usr/include/c++/7/string').exists(), f'Missing GCC 7 libstdc++ sysroot at {SYSROOT}'
assert (SYSROOT / 'usr/lib/x86_64-linux-gnu/libstdc++.so.6').exists(), f'Missing libstdc++.so.6 in {SYSROOT}'

def run(*args, cwd=WOC):
    sp.run([zig, *args], cwd=str(cwd), check=True)

stubs = []
for name, lib in [
    ('va', 'libva.so.1'),
    ('va-drm', 'libva-drm.so.1'),
    ('ias_avb', 'libias-media_transport-avb_ufipc_bridge.so.1'),
]:
    p = BUILD / lib
    stubs.append(str(p))
    if not p.exists():
        c = BUILD / (lib + '.c')
        with open(c, 'wb') as f:
            sp.run([sys.executable, str(CR / 'tools' / 'ramses_abi.py'), 'stub-source', str(WOC / 'abi' / f'lib{name}.symbols')], stdout=f, check=True)
        run('cc', *target, '-shared', '-fPIC', '-Wl,-soname,' + lib, str(c), '-o', str(p))

mk = (WOC / 'Makefile').read_text(encoding='utf-8').replace('\r\n', '\n').replace('\\\n', ' ')
def fields(k):
    return re.search('^' + k + r'\s*=\s*(.*)', mk, re.M).group(1).split()

decoder_str = ' '.join(fields('DECODER'))
mk = mk.replace('$(DECODER)', decoder_str).replace('$(KIT)', '../cluster-render/kit').replace('$(CR)', '../cluster-render')

src = fields('WOC_SRC') + fields('CR_SRC') + fields('SRC')[2:]
cpp_srcs = [s for s in src if not s.endswith('.c')]
c_srcs = [s for s in src if s.endswith('.c')]
out_bin = BUILD / 'waze-on-cluster'

# Use `zig cc` (NOT `zig c++`, which forces LLVM libc++) with Ubuntu 18.04
# GCC 7 libstdc++ headers & libstdc++.so.6 so dlopen("libvsomeip3.so.3") in
# guidance_link.cpp matches BMW MGU's exact GCC CXX11 libstdc++ ABI!
common_flags = [
    '-O3', '-msse4.2', '-mpopcnt', '-DNDEBUG', '-fvisibility=hidden',
    '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
    '-Wl,--dynamic-linker=/lib/ld-linux-x86-64.so.2', '-s',
    '-pthread', '-DWOC_VERSION="0.22.46"',
    *fields('CPPFLAGS'),
    '-isystem', '../cluster-render/dcsm/third_party/vsomeip/interface',
]
cxx_inc = [
    '-x', 'c++', '-std=c++14', '-D_GLIBCXX_USE_CXX11_ABI=1',
    '-I', str(SYSROOT / 'usr/include/c++/7'),
    '-I', str(SYSROOT / 'usr/include/x86_64-linux-gnu/c++/7'),
    '-I', str(SYSROOT / 'usr/include/c++/7/backward'),
]
link_args = [
    '-x', 'none',
    *stubs,
    str(SYSROOT / 'usr/lib/x86_64-linux-gnu/libstdc++.so.6'),
    str(SYSROOT / 'usr/lib/x86_64-linux-gnu/libgcc_s.so.1'),
    '-lm', '-lpthread', '-ldl',
]

cmd = ['cc', *target, *common_flags]
if c_srcs:
    cmd += ['-x', 'c', *c_srcs]
cmd += [*cxx_inc, *cpp_srcs, *link_args, '-o', str(out_bin)]
run(*cmd)

raw = out_bin.read_bytes()
print(f'Built {out_bin} ({len(raw)} bytes)')

# Strict ELF & C++ ABI verification (matching upstream waze-on-cluster 0.21.1)
from elftools.elf.elffile import ELFFile
with open(out_bin, 'rb') as f:
    elf = ELFFile(f)
    assert elf.header['e_machine'] == 'EM_X86_64', f"Bad arch: {elf.header['e_machine']}"
    interp = None
    for seg in elf.iter_segments():
        if seg.header.p_type == 'PT_INTERP':
            interp = seg.get_interp_name()
    assert interp == '/lib/ld-linux-x86-64.so.2', f'Bad interp: {interp}'
    dyn = elf.get_section_by_name('.dynamic')
    needed = [t.needed for t in dyn.iter_tags() if t.entry.d_tag == 'DT_NEEDED']
    print('PT_INTERP:', interp)
    print('DT_NEEDED:', needed)
    assert 'libstdc++.so.6' in needed, 'MUST dynamically link libstdc++.so.6 for libvsomeip3.so.3 ABI compatibility!'
    assert not any('mfx' in n.lower() for n in needed), f'Unexpected legacy libmfx in DT_NEEDED: {needed}'
    assert not any('libc++' in n.lower() for n in needed), f'Unexpected libc++ in DT_NEEDED: {needed}'
    assert not any('vsomeip' in n.lower() for n in needed), f'Unexpected vsomeip in DT_NEEDED: {needed}'
    assert b'_ZNSt3__1' not in raw, 'FATAL: libc++ symbols leaked into binary!'
    assert b'__cxx11' in raw, 'Missing GCC CXX11 libstdc++ symbols!'
    verneed = elf.get_section_by_name('.gnu.version_r')
    max_glibc = (0, 0)
    max_glibcxx = (0, 0, 0)
    vers = []
    if verneed:
        for _, aux in verneed.iter_versions():
            for v in aux:
                vers.append(v.name)
                m = re.match(r'GLIBC_(\d+)\.(\d+)', v.name)
                if m:
                    tup = (int(m.group(1)), int(m.group(2)))
                    if tup > max_glibc: max_glibc = tup
                m2 = re.match(r'GLIBCXX_(\d+)\.(\d+)(?:\.(\d+))?', v.name)
                if m2:
                    tup2 = (int(m2.group(1)), int(m2.group(2)), int(m2.group(3) or 0))
                    if tup2 > max_glibcxx: max_glibcxx = tup2
    print('Versions:', sorted(set(vers)))
    assert max_glibc <= (2, 27), f'GLIBC too new: {max_glibc}'
    assert max_glibcxx <= (3, 4, 25), f'GLIBCXX too new for BMW MGU: {max_glibcxx}'
    print(f'ELF + GCC libstdc++ ABI OK! Max GLIBC = {max_glibc[0]}.{max_glibc[1]}, Max GLIBCXX = {max_glibcxx[0]}.{max_glibcxx[1]}.{max_glibcxx[2]}')

# Build libwocpatch.so (pure C, no libstdc++, Slot 2 CarPlay lane hook)
out_patch = BUILD / 'libwocpatch.so'
run(
    'cc', *target,
    '-std=gnu99', '-Os', '-msse4.2', '-mpopcnt', '-Wall', '-Wextra', '-Werror',
    '-Wno-duplicate-decl-specifier',
    '-fPIC', '-fvisibility=hidden', '-D_FORTIFY_SOURCE=2',
    '-ffunction-sections', '-fdata-sections', '-fno-asynchronous-unwind-tables',
    '-shared', '-Wl,-z,now', '-Wl,-z,relro', '-Wl,--no-undefined', '-Wl,--gc-sections', '-s',
    '-o', str(out_patch), str(WOC / 'preload' / 'wocpatch.c'), '-ldl', '-lpthread'
)
patch_raw = out_patch.read_bytes()
print(f'Built {out_patch} ({len(patch_raw)} bytes)')
with open(out_patch, 'rb') as f:
    pelf = ELFFile(f)
    assert pelf.header['e_machine'] == 'EM_X86_64', f"Bad arch: {pelf.header['e_machine']}"
    pdyn = pelf.get_section_by_name('.dynamic')
    pneeded = sorted(t.needed for t in pdyn.iter_tags() if t.entry.d_tag == 'DT_NEEDED')
    print('libwocpatch DT_NEEDED:', pneeded)
    assert pneeded == ['libc.so.6', 'libdl.so.2', 'libpthread.so.0'], f'Unexpected libwocpatch DT_NEEDED: {pneeded}'
    pdynsym = pelf.get_section_by_name('.dynsym')
    pexp = sorted(s.name for s in pdynsym.iter_symbols() if s['st_shndx'] != 'SHN_UNDEF' and s['st_info']['bind'] in ('STB_GLOBAL', 'STB_WEAK') and s.name)
    for req in ('CinemoCreateIAP', 'CinemoCreateCarPlay', 'CinemoCreateAndroidAuto', 'setsockopt', 'open', 'fopen',
                '_ZN10vsomeip_v316application_impl4sendESt10shared_ptrINS_7messageEE'):
        assert req in pexp, f'Missing export {req} in libwocpatch.so'
    pver = pelf.get_section_by_name('.gnu.version_r')
    pmax_glibc = (0, 0)
    if pver:
        for _, aux in pver.iter_versions():
            for v in aux:
                m = re.match(r'GLIBC_(\d+)\.(\d+)', v.name)
                if m:
                    tup = (int(m.group(1)), int(m.group(2)))
                    if tup > pmax_glibc: pmax_glibc = tup
    assert pmax_glibc <= (2, 27), f'libwocpatch GLIBC too new: {pmax_glibc}'
    print(f'libwocpatch.so ELF OK! Max GLIBC = {pmax_glibc[0]}.{pmax_glibc[1]}, exports = {len(pexp)}')

# Build woc-cid-vision (on-demand Amap/CarPlay CID lane vision daemon, GCC 7 libstdc++ ABI)
out_vision = BUILD / 'woc-cid-vision'
vision_cmd = [
    'cc', *target,
    '-O2', '-DNDEBUG', '-fvisibility=hidden',
    '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
    '-Wl,--dynamic-linker=/lib/ld-linux-x86-64.so.2', '-s',
    '-pthread',
    *cxx_inc,
    str(WOC / 'cid_vision' / 'main.cpp'),
    str(WOC / 'cid_vision' / 'amap_lane_detector.cpp'),
    '-x', 'none',
    str(SYSROOT / 'usr/lib/x86_64-linux-gnu/libstdc++.so.6'),
    str(SYSROOT / 'usr/lib/x86_64-linux-gnu/libgcc_s.so.1'),
    '-lm', '-lpthread',
    '-o', str(out_vision),
]
run(*vision_cmd)
vraw = out_vision.read_bytes()
print(f'Built {out_vision} ({len(vraw)} bytes)')
with open(out_vision, 'rb') as f:
    velf = ELFFile(f)
    assert velf.header['e_machine'] == 'EM_X86_64', f"Bad arch: {velf.header['e_machine']}"
    assert b'_ZNSt3__1' not in vraw, 'FATAL: libc++ symbols leaked into woc-cid-vision!'
    vver = velf.get_section_by_name('.gnu.version_r')
    vmax_glibc = (0, 0)
    vmax_glibcxx = (0, 0, 0)
    if vver:
        for _, aux in vver.iter_versions():
            for v in aux:
                m = re.match(r'GLIBC_(\d+)\.(\d+)', v.name)
                if m:
                    tup = (int(m.group(1)), int(m.group(2)))
                    if tup > vmax_glibc: vmax_glibc = tup
                m2 = re.match(r'GLIBCXX_(\d+)\.(\d+)(?:\.(\d+))?', v.name)
                if m2:
                    tup2 = (int(m2.group(1)), int(m2.group(2)), int(m2.group(3) or 0))
                    if tup2 > vmax_glibcxx: vmax_glibcxx = tup2
    assert vmax_glibc <= (2, 27), f'woc-cid-vision GLIBC too new: {vmax_glibc}'
    assert vmax_glibcxx <= (3, 4, 25), f'woc-cid-vision GLIBCXX too new: {vmax_glibcxx}'
    print(f'woc-cid-vision ELF OK! Max GLIBC = {vmax_glibc[0]}.{vmax_glibc[1]}, Max GLIBCXX = {vmax_glibcxx[0]}.{vmax_glibcxx[1]}.{vmax_glibcxx[2]}')
