#!/usr/bin/env python3
"""Packs the VPK without vita-pack-vpk: on Windows its command line (one argument for every shader) is too long.
usage: pack_vpk.py <build folder>"""
import glob, os, sys, zipfile
V = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
B = sys.argv[1]
F = {'sce_sys/param.sfo': B + '/param.sfo', 'eboot.bin': B + '/eboot.bin', 'cacert.pem': V + '/res/cacert.pem',
     'module/restv_kctrl.skprx': B + '/restv_kctrl.skprx', 'module/repad.skprx': B + '/repad.skprx',
     'assets/blankArtwork.png': V + '/sce_sys_src/blankArtwork.png'}
for p in glob.glob(V + '/sce_sys/**/*.*', recursive=True):
    F[os.path.relpath(p, V).replace('\\', '/')] = p
for p in glob.glob(V + '/shader_pack/*.gxp') + glob.glob(V + '/shader_pack/*.txt'):
    F['shaders/' + os.path.basename(p)] = p
with zipfile.ZipFile(B + '/saturn-vita.vpk', 'w', zipfile.ZIP_DEFLATED) as z:
    for n, p in F.items():
        z.write(p, n)
print(len(F), 'files', os.path.getsize(B + '/saturn-vita.vpk'))
