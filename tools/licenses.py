#!/usr/bin/env python3
"""Collect the licence texts of everything inside the APK into one file (Settings > Advanced > Licences).
usage: licenses.py <out.txt>"""
import glob, os, sys
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(ROOT)
V = 'build/vkd3d-src'
PARTS = [
    ('This app', 'LICENSE'), ('Third-party notices', 'THIRD_PARTY_NOTICES.md'),
    ('MAKO FG', 'android/app/src/main/assets/mako-fg/LICENSE-MAKO-FG.txt'),
    ('Bloodframe', 'third_party/bloodframe/LICENSE-bloodframe.md'),
    ('vkd3d-proton', V + '/LICENSE'), ('GNU LGPL 2.1 (vkd3d-proton)', V + '/COPYING'),
    ('dxil-spirv', V + '/subprojects/dxil-spirv/LICENSE.MIT'),
    ('dxbc-spirv', V + '/subprojects/dxil-spirv/subprojects/dxbc-spirv/LICENSE'),
    ('SPIR-V headers', V + '/khronos/SPIRV-Headers/LICENSE'), ('Vulkan headers', V + '/khronos/Vulkan-Headers/LICENSE.md'),
    ('DXVK Native', 'third_party/dxvk-native/LICENSE'), ('SDL', 'third_party/SDL3-3.2.12/LICENSE.txt'),
    ('libadrenotools', 'third_party/libadrenotools/LICENSE'),
] + [(os.path.splitext(os.path.basename(f))[0], f) for f in sorted(glob.glob('licenses/*'))]

def main():
    out, seen = [], {}
    for name, path in PARTS:
        out.append((name, open(path, encoding='utf-8', errors='replace').read()))   # a missing licence stops the build
    crates = sorted(glob.glob(os.path.join(os.environ.get('CARGO_HOME', 'work/cargo'), 'registry/src/*/*')))
    if not crates: sys.exit('licenses.py: no Rust crates found')
    for c in crates:
        for f in sorted(glob.glob(c + '/LICEN[SC]E*') + glob.glob(c + '/COPYING*')):
            if os.path.isfile(f): seen.setdefault(open(f, encoding='utf-8', errors='replace').read().strip(), []).append(os.path.basename(c))
    out += [('Rust: ' + ', '.join(dict.fromkeys(names)), text) for text, names in seen.items()]
    with open(sys.argv[1], 'w', encoding='utf-8', newline='\n') as o:
        for name, text in out: o.write('=== ' + name + ' ===\n\n' + text.replace('\r\n', '\n').strip() + '\n\n\n')
    print(len(out), 'licence texts')

main()
