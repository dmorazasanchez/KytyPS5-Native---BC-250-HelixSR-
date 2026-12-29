#!/usr/bin/env python3
"""Build distributable containers from a fully staged, validated AppDir."""
from pathlib import Path
import hashlib, json, os, stat, subprocess as sp, sys, tarfile, zipfile
if len(sys.argv)<4:raise SystemExit('usage: package-final.py AppDir dist manifest|tar|zip|appimage [appimagetool]')
a=Path(sys.argv[1]).resolve();d=Path(sys.argv[2]).resolve();kind=sys.argv[3]
d.mkdir(parents=True,exist_ok=True)
v=(a/'VERSION').read_text().strip()
name = {
    '0.1.0': 'KytyPS5-Native-BC-250-0.1.0-x86_64',
    '0.1.1': 'KytyPS5-Native-BC-250-0.1.1-x86_64',
    '0.1.2': 'KytyPS5-Native-BC-250-0.1.2-x86_64',
    '0.1.3': 'KytyPS5-Native-BC-250-0.1.3-x86_64',
    '0.1.5': 'KytyPS5-Native-BC-250-0.1.5-x86_64',
    '0.1.6': 'KytyPS5-Native-BC-250-0.1.6-x86_64',
    '0.1.7': 'KytyPS5-Native-BC-250-0.1.7-x86_64',
    '0.1.8': 'KytyPS5-Native-BC-250-0.1.8-x86_64',
    '0.1.9': 'KytyPS5-Native-BC-250-0.1.9-x86_64',
    '0.2.0': 'KytyPS5-Native-BC-250-0.2.0-x86_64',
    '0.2.1': 'KytyPS5-Native-BC-250-0.2.1-x86_64',
    '0.1.4': 'KytyPS5-Native-BC-250-0.1.4-x86_64',
    '0.1.2-test': 'KytyPS5-Native-BC-250-0.1.2-test-x86_64',
    '2026.12.03-beta16': 'KytyPS5-BC250-Beta16-x86_64',
}.get(v, f'KytyPS5-BC250-{v}-x86_64')
if kind=='manifest':
    def digest(p):
        with p.open('rb') as f:return hashlib.file_digest(f,'sha256').hexdigest()
    files=[]
    for p in sorted(a.rglob('*')):
        if p.is_symlink():
            link=Path(os.readlink(p))
            if link.is_absolute() or not p.resolve().is_relative_to(a) or not p.exists():raise RuntimeError('invalid link '+str(p))
        elif p.is_file() and p.name!='FILES.sha256':
            files.append(digest(p)+'  '+p.relative_to(a).as_posix())
    (a/'FILES.sha256').write_text('\n'.join(files)+'\n')
    print(len(files),'regular files hashed')
elif kind=='tar':
    def neutral(info):info.uid=info.gid=0;info.uname=info.gname='root';return info
    dest=d/(name+'.tar.gz')
    temp=dest.with_suffix('.gz.part')
    with tarfile.open(temp,'w:gz',compresslevel=3,dereference=False) as t:t.add(a,arcname=name,filter=neutral)
    temp.replace(dest)
elif kind=='zip':
    dest=d/(name+'.zip');temp=dest.with_suffix('.zip.part')
    with zipfile.ZipFile(temp,'w',compression=zipfile.ZIP_DEFLATED,compresslevel=3,allowZip64=True) as z:
        for p in sorted(a.rglob('*')):
            arc=name+'/'+p.relative_to(a).as_posix()
            if p.is_symlink():
                info=zipfile.ZipInfo(arc);info.create_system=3;info.external_attr=(stat.S_IFLNK|0o777)<<16
                z.writestr(info,os.readlink(p).encode())
            elif p.is_file() or p.is_dir():z.write(p,arc)
    temp.replace(dest)
elif kind=='appimage':
    tool=Path(sys.argv[4]).resolve()
    dest=d/(name+'.AppImage');temp=dest.with_suffix('.AppImage.part')
    env=dict(os.environ,ARCH='x86_64',PATH=str(tool.parent)+':'+os.environ['PATH'])
    command = [str(tool), '--comp', 'zstd', '--mksquashfs-opt', '-processors',
               '--mksquashfs-opt', '4', '-n']
    if runtime := os.environ.get('KYTY_APPIMAGE_RUNTIME'):
        command.extend(['--runtime-file', str(Path(runtime).resolve(strict=True))])
    sp.run([*command, str(a), str(temp)], env=env, check=True)
    temp.chmod(0o755);temp.replace(dest)
else:raise SystemExit('unknown kind')
print(kind,'complete',flush=True)
