"""Make the release zip from a build: release\\CrimsonDesertTrainer_<version>.zip with xinput1_4.dll, INSTALL.txt and the
CrimsonTrainer folder (native.dll + data), the same layout as the official download. Prints SHA-256 checksums.
Usage: build.bat, then  python package.py <version>   (the version must match src\\version.h)"""
import hashlib
import os
import re
import shutil
import sys
import zipfile

ROOT = os.path.dirname(os.path.abspath(__file__))
PKG = os.path.join(ROOT, 'release', 'package')
OUT = os.path.join(PKG, 'CrimsonTrainer')


def main():
    if len(sys.argv) < 2:
        sys.exit('usage: python package.py <version>')
    ver = sys.argv[1]
    t = open(os.path.join(ROOT, 'src', 'version.h'), encoding='utf-8').read()
    if ver != re.search(r'#define CT_VERSION_STR "([^"]+)"', t).group(1):
        sys.exit('version does not match src\\version.h')
    if os.path.isdir(PKG):
        shutil.rmtree(PKG)
    shutil.copytree(os.path.join(ROOT, 'data'), OUT)
    for src, dst in (('native.dll', OUT), ('xinput1_4.dll', PKG)):
        p = os.path.join(ROOT, 'bin', src)
        if not os.path.isfile(p):
            sys.exit('missing bin\\' + src + ' - run build.bat first')
        shutil.copy2(p, dst)
    shutil.copy2(os.path.join(ROOT, 'LICENSE'), os.path.join(OUT, 'LICENSE.txt'))
    shutil.copy2(os.path.join(ROOT, 'THIRD_PARTY_NOTICES.txt'), OUT)
    shutil.copy2(os.path.join(ROOT, 'INSTALL.txt'), PKG)
    z = os.path.join(ROOT, 'release', 'CrimsonDesertTrainer_' + ver + '.zip')
    with zipfile.ZipFile(z, 'w', zipfile.ZIP_DEFLATED) as zf:
        for dp, _, fs in os.walk(PKG):
            for f in fs:
                p = os.path.join(dp, f)
                zf.write(p, os.path.relpath(p, PKG))
    print('zip', z)
    for p in (z, os.path.join(PKG, 'xinput1_4.dll'), os.path.join(OUT, 'native.dll')):
        print('  sha256', os.path.basename(p), hashlib.sha256(open(p, 'rb').read()).hexdigest())


if __name__ == '__main__':
    main()
