#!/usr/bin/env python3
"""Install beta-owned helper/session files under /var and /etc, without changing boot/kernel settings."""
import argparse, datetime, json, os, pwd, re, shlex, shutil, subprocess, time
from pathlib import Path

SYSTEM = Path('/var/lib/kyty-beta-system')
SESSION_TOOLS = SYSTEM / 'session-runtime'
SESSION_LOADER = '/lib64/ld-linux-x86-64.so.2'
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('action', choices=['--install-helper','--install-gaming-mode','--uninstall-system']) if False else None
p.add_argument('--install-helper', action='store_true')
p.add_argument('--install-zswap-helper', action='store_true', help='Opt in to the narrowly scoped per-game zswap shrinker helper service')
p.add_argument('--uninstall-zswap-helper', action='store_true', help='Remove only the per-game zswap shrinker helper service')
p.add_argument('--disable-zswap-shrinker', action='store_true', help='Opt in to the system-wide zswap shrinker setting; restored on uninstall')
p.add_argument('--allow-session-swap', action='store_true', help='Allow swapping in the dedicated Gamescope session (default in Beta 13)')
p.add_argument('--disable-session-swap', action='store_true', help='Opt in to MemorySwapMax=0 in the dedicated Gamescope session')
p.add_argument('--adaptive-sync', action='store_true', help='Opt in to Gamescope --adaptive-sync (VRR) in Dedicated PS5 Gaming Mode (off by default to avoid VRR/LFC blanking on GUI input)')
p.add_argument('--force-composition', action='store_true', help='Opt in to Gamescope --force-composition (disables DRM direct scanout) in Dedicated PS5 Gaming Mode')
p.add_argument('--disable-layers', action='store_true', help='Opt in to Gamescope --disable-layers (disables libliftoff hardware planes) in Dedicated PS5 Gaming Mode')
p.add_argument('--install-gaming-mode', action='store_true')
p.add_argument('--uninstall-system', action='store_true')
p.add_argument('--payload', type=Path)
p.add_argument('--launcher', type=Path)
p.add_argument('--user')
p.add_argument('--dry-run', action='store_true')
p.add_argument('--output', type=Path, help='Write generated files here during --dry-run')
a = p.parse_args()
source = a.payload or Path(__file__).resolve().parent
account = pwd.getpwnam(a.user) if a.user else pwd.getpwuid(int(os.environ.get('SUDO_UID', os.getuid())))
if account.pw_uid == 0 and not (a.uninstall_system or a.uninstall_zswap_helper): p.error('Choose the tester account with --user USER when running directly as root')
if not re.fullmatch(r'[a-zA-Z_][a-zA-Z0-9_.-]*\$?', account.pw_name): p.error('Unsupported account name')
launcher = (a.launcher or source / 'AppRun').resolve()
if any(c in str(launcher) for c in '\n\r%'): p.error('Launcher path cannot contain newlines or percent signs')

def select_session_tools():
    return {'gamescope': Path('/usr/bin/gamescope')}

session_tools = select_session_tools() if a.install_gaming_mode else {}
bundled_tools = []
session_payload = source / 'system/session-runtime'

def write_generated(dest, content, mode):
    if mode is None:
        dest.symlink_to(content.decode())
    else:
        dest.write_bytes(content)
        dest.chmod(mode)


def generated_files():
    files = {}
    def add(path, content, mode=0o644): files[str(path)] = (content.encode() if isinstance(content,str) else content, mode)
    if a.install_helper:
        if a.disable_zswap_shrinker and Path('/sys/module/zswap/parameters/shrinker_enabled').exists():
            add('/etc/tmpfiles.d/kyty-beta-zswap.conf', '# Kyty Beta: optional system-wide zswap shrinker policy\nw /sys/module/zswap/parameters/shrinker_enabled - - - - N\n')
        add(SYSTEM / 'kyty-lodhw', (source / 'system/kyty-lodhw').read_bytes(), 0o755)
        add('/etc/systemd/system/kyty-lodhw.service', '[Unit]\nDescription=Kyty BC-250 GPU helper (beta)\nAfter=systemd-udev-settle.service\nWants=systemd-udev-settle.service\n[Service]\nType=simple\nExecStart=' + str(SYSTEM) + '/kyty-lodhw /run/kyty-lodhw.sock ' + str(account.pw_gid) + '\nRestart=on-failure\nRestartSec=2\n[Install]\nWantedBy=multi-user.target\n')
    if a.install_zswap_helper:
        add(SYSTEM / 'kyty-zswap-helper', (source / 'system/kyty-zswap-helper').read_bytes(), 0o755)
        zswap_unit = (
            '[Unit]\n'
            'Description=Kyty BC-250 per-game zswap shrinker helper (opt-in)\n'
            'After=local-fs.target\n\n'
            '[Service]\n'
            'Type=simple\n'
            'RuntimeDirectory=kyty-zswap-helper\n'
            'RuntimeDirectoryMode=0755\n'
            'RuntimeDirectoryPreserve=yes\n'
            'ExecStart=' + str(SYSTEM) + '/kyty-zswap-helper --socket /run/kyty-zswap-helper/control.sock --state-dir /run/kyty-zswap-helper --gid ' + str(account.pw_gid) + '\n'
            'Restart=on-failure\n'
            'RestartSec=1\n'
            'NoNewPrivileges=yes\n'
            'ProtectSystem=strict\n'
            'ProtectHome=yes\n'
            'PrivateTmp=yes\n'
            'PrivateDevices=yes\n'
            'ProtectKernelModules=yes\n'
            'ProtectKernelLogs=yes\n'
            'ProtectControlGroups=yes\n'
            'RestrictNamespaces=yes\n'
            'RestrictRealtime=yes\n'
            'RestrictSUIDSGID=yes\n'
            'MemoryDenyWriteExecute=yes\n'
            'LockPersonality=yes\n'
            'ReadWritePaths=-/sys/module/zswap/parameters/shrinker_enabled /run/kyty-zswap-helper\n'
            'CapabilityBoundingSet=CAP_CHOWN CAP_FOWNER CAP_DAC_OVERRIDE\n'
            'AmbientCapabilities=\n\n'
            '[Install]\n'
            'WantedBy=multi-user.target\n'
        )
        add('/etc/systemd/system/kyty-zswap-helper.service', zswap_unit)
    if a.install_gaming_mode:
        if bundled_tools:
            for file in sorted(session_payload.rglob('*')):
                if file.is_symlink():
                    raise RuntimeError(f'Unexpected link in session runtime payload: {file.name}')
                if file.is_file():
                    add(SESSION_TOOLS / file.relative_to(session_payload), file.read_bytes(),
                        0o755 if file.stat().st_mode & 0o111 else 0o644)
        if Path('/usr/lib/systemd/system/systemd-userdbd.service').is_file():
            add('/etc/systemd/system/ps5-minimal-session.service.d/10-keep-userdbd.conf',
                '[Unit]\nRequires=systemd-userdbd.service\nAfter=systemd-userdbd.service\n')
        original = source / 'system/session'
        home = account.pw_dir
        prefix = str(SYSTEM / 'session')
        for f in original.iterdir():
            if not f.is_file() or f.name in ('org.bc250.ps5.minimal.policy','ps5-minimal.desktop','ps5-minimal-mode.desktop'): continue
            text = f.read_text()
            for name, path in session_tools.items():
                text = text.replace(f'/usr/bin/{name}', str(path))
            # Templates use @PLACEHOLDERS@ for the account and the launcher this session starts.
            text = text.replace('@KYTYPS5_LAUNCHER@', shlex.quote(str(launcher)))
            text = text.replace('@KYTYPS5_FRONTEND@', str(SYSTEM / 'launch-user'))
            text = text.replace('/usr/local/libexec/', prefix + '/').replace('/usr/local/bin/ps5-minimal-start', prefix + '/ps5-minimal-start')
            text = text.replace('@USER@', account.pw_name).replace('@GROUP@', str(account.pw_gid))
            text = text.replace('@UID@', str(account.pw_uid)).replace('@HOME@', home)
            if f.name == 'ps5-minimal-control':
                text = text.replace('                 Path("/usr/lib/steamos/steam-set-session")):', '                 Path("/usr/bin/pkexec")):')
                text = text.replace('    run("/usr/lib/steamos/steam-set-session", "plasma.desktop")', '    if Path("/usr/lib/steamos/steam-set-session").is_file():\n        run("/usr/lib/steamos/steam-set-session", "plasma.desktop")')
            if f.name == 'ps5-minimal.pam' and not Path('/etc/pam.d/system-local-login').exists():
                text = text.replace('system-local-login', 'system-auth')
            if f.name == 'ps5-minimal-session.service' and a.disable_session_swap and not a.allow_session_swap:
                text = text.replace('[Service]\n', '[Service]\nMemorySwapMax=0\n',1)
            if f.name.endswith(('.service','.timer','.target')):
                target = Path('/etc/systemd/system') / f.name
            elif f.name == 'ps5-minimal.pam': target = Path('/etc/pam.d/ps5-minimal')
            elif f.name == 'dbus-session.conf': target = Path('/etc/ps5-minimal/dbus-session.conf')
            else: target = SYSTEM / 'session' / f.name
            add(target, text, 0o755 if target.parent == SYSTEM / 'session' else 0o644)
        add('/etc/ps5-minimal/compositor.conf', (
            '# KytyPS5 Dedicated PS5 Gaming Mode compositor options.\n'
            '# Override per user in ~/.config/KytyPS5-Beta/gaming-mode.conf.\n'
            f'PS5_MINIMAL_ADAPTIVE_SYNC={1 if a.adaptive_sync else 0}\n'
            f'PS5_MINIMAL_FORCE_COMPOSITION={1 if a.force_composition else 0}\n'
            f'PS5_MINIMAL_DISABLE_LAYERS={1 if a.disable_layers else 0}\n'
        ))
        add(SYSTEM / 'launch-user', '#!/usr/bin/env bash\nexec ' + shlex.quote(str(launcher)) + ' "$@"\n', 0o755)
        rule = '''polkit.addRule(function(action, subject) {
    if (action.id === "org.freedesktop.policykit.exec" &&
        action.lookup("program") === %s && subject.user === %s && subject.local && subject.active)
        return polkit.Result.YES;
});
''' % (json.dumps(prefix + '/ps5-minimal-control'), json.dumps(account.pw_name))
        add('/etc/polkit-1/rules.d/49-kyty-beta-minimal.rules', rule)
    return files

def host_preflight():
    if not launcher.is_file() or not os.access(launcher, os.X_OK): raise RuntimeError('Keep the launcher/AppImage in a permanent executable location: ' + str(launcher))
    if a.install_gaming_mode:
        required = ['gamescope','Xwayland','dbus-run-session','pipewire','pipewire-pulse','wireplumber','pkexec','systemctl','loginctl']
        missing = [n for n in required if not shutil.which(n)]
        if missing: raise RuntimeError('Minimal session dependencies missing: ' + ', '.join(missing) + '. Use the desktop/Steam Game Mode launch path until these are installed.')
        version = subprocess.check_output(['systemctl','--version'], text=True).split()[1]
        if int(version) < 256: raise RuntimeError('Minimal session needs systemd >= 256 for user-light PAM sessions')
        if not Path('/etc/pam.d/system-local-login').exists() and not Path('/etc/pam.d/system-auth').exists(): raise RuntimeError('No supported PAM login account policy found')
        help_text = subprocess.run(['/usr/bin/gamescope','--help'], capture_output=True, text=True, timeout=10)
        help_text = help_text.stdout + help_text.stderr
        required_flags = ['--backend', '--expose-wayland', '--xwayland-count']
        if a.adaptive_sync: required_flags.append('--adaptive-sync')
        if a.force_composition: required_flags.append('--force-composition')
        if a.disable_layers: required_flags.append('--disable-layers')
        for flag in required_flags:
            if flag not in help_text: raise RuntimeError('Host Gamescope does not support '+flag)

def main():
    if not any((a.install_helper,a.install_zswap_helper,a.uninstall_zswap_helper,a.install_gaming_mode,a.uninstall_system)): p.error('Choose an action')
    if a.disable_zswap_shrinker and not a.install_helper: p.error('--disable-zswap-shrinker requires --install-helper')
    if a.allow_session_swap and not a.install_gaming_mode: p.error('--allow-session-swap requires --install-gaming-mode')
    if a.dry_run:
        files = generated_files() if not (a.uninstall_system or a.uninstall_zswap_helper) else {}
        if a.output:
            for path, (data, mode) in files.items():
                dest = a.output / path.lstrip('/'); dest.parent.mkdir(parents=True, exist_ok=True)
                dest.unlink(missing_ok=True)
                write_generated(dest, data, mode)
        print(json.dumps({'user':account.pw_name,'uid':account.pw_uid,'gid':account.pw_gid,'launcher':str(launcher),'files':list(files),'system_changed':False}, indent=2))
        return
    if os.geteuid() != 0: raise RuntimeError('Use AppRun --install-helper, --install-zswap-helper, or --install-gaming-mode (sudo required)')
    manifest_file = SYSTEM / 'install-manifest.json'
    if a.uninstall_zswap_helper:
        subprocess.run(['systemctl','disable','--now','kyty-zswap-helper.service'], check=False)
        for path in ('/etc/systemd/system/kyty-zswap-helper.service', str(SYSTEM / 'kyty-zswap-helper')):
            Path(path).unlink(missing_ok=True)
        if manifest_file.exists():
            manifest = json.loads(manifest_file.read_text())
            for path in ('/etc/systemd/system/kyty-zswap-helper.service', str(SYSTEM / 'kyty-zswap-helper')):
                manifest.get('files', {}).pop(path, None)
            manifest_file.write_text(json.dumps(manifest, indent=2) + '\n')
        subprocess.run(['systemctl','daemon-reload'], check=True)
        print('Removed per-game zswap shrinker helper service. Existing GPU helper, saves and settings retained.')
        return
    if a.uninstall_system:
        if Path('/run/ps5-minimal/state.json').exists(): raise RuntimeError('Return to desktop before uninstalling the session')
        if not manifest_file.exists(): raise RuntimeError('No beta system installation manifest found')
        manifest = json.loads(manifest_file.read_text())
        if '/etc/systemd/system/kyty-lodhw.service' in manifest['files']:
            subprocess.run(['systemctl','disable','--now','kyty-lodhw.service'], check=False)
        if '/etc/systemd/system/kyty-zswap-helper.service' in manifest['files']:
            subprocess.run(['systemctl','disable','--now','kyty-zswap-helper.service'], check=False)
        for path, entry in reversed(list(manifest['files'].items())):
            dest = Path(path)
            if entry['backup']:
                dest.unlink(missing_ok=True)
                shutil.copy2(entry['backup'], dest, follow_symlinks=False)
            else: dest.unlink(missing_ok=True)
        param=Path('/sys/module/zswap/parameters/shrinker_enabled')
        previous=manifest.get('zswap_shrinker_previous')
        if previous in ('Y','N') and param.exists():
            try:
                if param.read_text().strip()=='N': param.write_text(previous+'\n')
            except OSError as exc: print('Could not restore live zswap setting: '+str(exc))
        subprocess.run(['systemctl','daemon-reload'], check=True)
        if manifest.get('helper_was_enabled'): subprocess.run(['systemctl','enable','kyty-lodhw.service'], check=True)
        if manifest.get('helper_was_active'): subprocess.run(['systemctl','start','kyty-lodhw.service'], check=True)
        manifest_file.rename(SYSTEM / ('uninstalled-' + datetime.datetime.now().strftime('%Y%m%d-%H%M%S') + '.json'))
        print('Removed beta system files and restored backed-up definitions. Beta saves/settings retained.')
        return
    host_preflight()
    files = generated_files()
    SYSTEM.mkdir(parents=True, exist_ok=True)
    SYSTEM.chmod(0o755)
    manifest = json.loads(manifest_file.read_text()) if manifest_file.exists() else {'files':{}, 'helper_was_active': subprocess.run(['systemctl','is-active','--quiet','kyty-lodhw.service']).returncode == 0, 'helper_was_enabled': subprocess.run(['systemctl','is-enabled','--quiet','kyty-lodhw.service']).returncode == 0}
    backup = SYSTEM / 'backups' / datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
    for path, (content, mode) in files.items():
        dest = Path(path)
        if path not in manifest['files']:
            saved = None
            if dest.exists() or dest.is_symlink():
                target = backup / path.lstrip('/'); target.parent.mkdir(parents=True, exist_ok=True); shutil.copy2(dest, target, follow_symlinks=False); saved = str(target)
            manifest['files'][path] = {'backup':saved}
            manifest_file.write_text(json.dumps(manifest, indent=2) + '\n')
        dest.parent.mkdir(parents=True, exist_ok=True)
        temporary = dest.with_name(dest.name + '.kyty-beta-new')
        temporary.unlink(missing_ok=True)
        write_generated(temporary, content, mode)
        os.chown(temporary, 0, 0, follow_symlinks=False)
        temporary.replace(dest)
    if a.install_helper and a.disable_zswap_shrinker:
        param=Path('/sys/module/zswap/parameters/shrinker_enabled')
        if param.exists():
            before=param.read_text().strip()
            if 'zswap_shrinker_previous' not in manifest:
                manifest['zswap_shrinker_previous']=before
                manifest_file.write_text(json.dumps(manifest,indent=2)+'\n')
            param.write_text('N\n')
            print('Opt-in zswap shrinker disabled; system policy recorded for uninstall.')
        else: print('No zswap shrinker switch on this kernel; unchanged.')
    subprocess.run(['systemctl','daemon-reload'], check=True)
    if a.install_helper:
        subprocess.run(['systemctl','enable','kyty-lodhw.service'], check=True)
        subprocess.run(['systemctl','restart','kyty-lodhw.service'], check=True)
    if a.install_zswap_helper:
        subprocess.run(['systemctl','enable','kyty-zswap-helper.service'], check=True)
        subprocess.run(['systemctl','restart','kyty-zswap-helper.service'], check=True)
        sock = Path('/run/kyty-zswap-helper/control.sock')
        deadline = time.monotonic() + 2.0
        while not sock.exists() and time.monotonic() < deadline:
            time.sleep(0.05)
        print('Installed opt-in per-game zswap shrinker helper (kyty-zswap-helper.service). No boot parameters changed.')
    if a.install_gaming_mode:
        if bundled_tools:
            print('Installed bundled session tools: ' + ', '.join(bundled_tools))
        print('Minimal mode installed but not started. It closes your login/apps and stops background services while active.')
        print('Enter from a local desktop: pkexec ' + str(SYSTEM / 'session/ps5-minimal-control') + ' enter')
        print('Recovery: Ctrl+Alt+F4, log in, then sudo ' + str(SYSTEM / 'session/ps5-minimal-control') + ' desktop')
        print('On hosts without Valve steam-set-session, returning restores the configured display-manager session/login screen.')
    print('System files use /var/lib and /etc. No read-only root unlock, boot change, or kernel change was made.')

if __name__ == '__main__':
    try: main()
    except Exception as e: raise SystemExit(str(e))
