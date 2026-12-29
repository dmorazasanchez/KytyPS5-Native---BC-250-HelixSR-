#!/usr/bin/env python3
"""Read-only BC-250 checks shared by first launch and the diagnostic command."""
import ctypes
import fcntl
import json
import os
import platform
import re
import resource
import struct
import subprocess
import sys
from pathlib import Path

BUNDLE = Path(__file__).resolve().parent
BC250 = {'0x13fe', '0x13f9', '0x13da'}


def read(path):
    try:
        return Path(path).read_text().strip()
    except OSError:
        return ''


def command(*args, timeout=4):
    try:
        result = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                check=True, text=True, timeout=timeout)
        return result.stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return ''


def drm_probe(node):
    with open(node, 'r+b', buffering=0) as device:
        drm = ctypes.CDLL('libdrm.so.2')
        drm.drmGetCap.argtypes = [ctypes.c_int, ctypes.c_uint64, ctypes.POINTER(ctypes.c_uint64)]
        result = {}
        for key, capability in (('syncobj', 0x13), ('syncobj_timeline', 0x14)):
            value = ctypes.c_uint64()
            result[key] = bool(value.value) if drm.drmGetCap(device.fileno(), capability, ctypes.byref(value)) == 0 else None
        return result


def kfd_version():
    with open('/dev/kfd', 'r+b', buffering=0) as device:
        # AMDKFD_IOC_GET_VERSION on x86-64, returning two u32 fields.
        value = fcntl.ioctl(device.fileno(), 0x80084b01, bytes(8))
        return '%d.%d' % struct.unpack('=II', value)


def startup_evidence(log_dir):
    patterns = re.compile(r'GEM_VA2|VA_DEFER requested|explicit sync|defer.*TLB|PRT remainder|KFD queue|\bEOP\b', re.I)
    try:
        logs = sorted(log_dir.glob('*.log'), key=lambda path: path.stat().st_mtime, reverse=True)
        for log in logs[:5]:
            with log.open('rb') as stream:
                lines = stream.read(1024 * 1024).decode(errors='replace').splitlines()
            matches = [line.strip() for line in lines if patterns.search(line)]
            if matches:
                return {'log': log.name, 'messages': matches[:30]}
    except OSError:
        pass
    return None


def report():
    state = Path(os.environ.get('KYTYPS5_STATE_ROOT') or
                 Path(os.environ.get('XDG_STATE_HOME') or Path.home() / '.local/state') / 'KytyPS5-Beta')
    data_root = Path(os.environ.get('KYTYPS5_DATA_ROOT') or
                     Path(os.environ.get('XDG_DATA_HOME') or Path.home() / '.local/share') / 'KytyPS5-Beta')
    data = {'version': read(BUNDLE / 'VERSION'), 'os': read('/etc/os-release'), 'kernel': platform.release(),
            'architecture': platform.machine(), 'checks': [], 'notes': [], 'warnings': []}

    def check(name, ok, detail):
        data['checks'].append({'name': name, 'ok': bool(ok), 'detail': detail})

    libc = ctypes.CDLL(None)
    libc.gnu_get_libc_version.restype = ctypes.c_char_p
    version = libc.gnu_get_libc_version().decode()
    data['glibc'] = version
    check('glibc >= 2.38 for the consolidated core', tuple(map(int, version.split('.')[:2])) >= (2, 38), version)
    flags = next((line.split(':', 1)[1].split() for line in read('/proc/cpuinfo').splitlines()
                  if line.startswith('flags')), [])
    required = {'avx', 'avx2', 'bmi1', 'bmi2', 'fma', 'f16c', 'movbe', 'abm', 'xsave', 'sse4_2'}
    missing = required.difference(flags)
    check('x86-64-v3 CPU', not missing, ', '.join(sorted(missing)) if missing else 'Available')
    data['cpu'] = {'available_logical_cpus': len(os.sched_getaffinity(0)), 'flags': flags}
    data['memory'] = [line for line in read('/proc/meminfo').splitlines()
                      if line.startswith(('MemTotal:', 'MemAvailable:', 'SwapTotal:', 'SwapFree:'))]
    data['swap'] = {'devices': read('/proc/swaps').splitlines()[1:],
                    'zswap': read('/sys/module/zswap/parameters/enabled'),
                    'zswap_shrinker': read('/sys/module/zswap/parameters/shrinker_enabled'),
                    'zram': [node.name for node in Path('/sys/block').glob('zram*')]}
    data['schedulers'] = {'sched_ext': read('/sys/kernel/sched_ext/state'),
                          'active_scx': read('/sys/kernel/sched_ext/root/ops'),
                          'policies': [name.removeprefix('SCHED_') for name in
                                       ('SCHED_OTHER', 'SCHED_BATCH', 'SCHED_IDLE', 'SCHED_FIFO', 'SCHED_RR')
                                       if hasattr(os, name)]}

    devices = []
    for path in sorted(Path('/sys/class/drm').glob('renderD*')):
        device = path / 'device'
        uid = read(device / 'device')
        node = {'node': '/dev/dri/' + path.name, 'vendor': read(device / 'vendor'), 'device': uid,
                'driver': (device / 'driver').resolve().name if (device / 'driver').is_symlink() else None,
                'memory_bytes': {key: int(value) for key in ('vram', 'gtt', 'vis_vram')
                                 if (value := read(device / f'mem_info_{key}_total')).isdigit()}}
        try:
            node['drm'] = drm_probe(node['node'])
        except OSError as error:
            node['error'] = str(error)
        devices.append(node)
    data['render_devices'] = devices
    bc250 = [node for node in devices if node['vendor'] == '0x1002' and node['device'] in BC250]
    check('BC-250 GPU', bc250, ', '.join(node['node'] + ' ' + node['device'] for node in bc250) or 'No BC-250 render node')
    check('BC-250 DRM open', any('drm' in node for node in bc250),
          'Open /dev/dri/renderD* with read/write access. Check render-device permissions if this fails.')
    try:
        data['kfd_version'] = kfd_version()
        check('KFD ioctl', True, data['kfd_version'])
    except OSError as error:
        check('KFD ioctl', False, f'{error}. Check AMDGPU/KFD support and /dev/kfd permissions.')
    kfd_topology = []
    for path in sorted(Path('/sys/class/kfd/kfd/topology/nodes').glob('*/properties')):
        props = dict(line.split(maxsplit=1) for line in read(path).splitlines() if len(line.split()) >= 2)
        simds = int(props.get('simd_count', 0))
        per_cu = int(props.get('simd_per_cu', 0))
        if simds and per_cu:
            kfd_topology.append({'node': path.parent.name, 'active_compute_units': simds // per_cu,
                                 'gfx_target_version': props.get('gfx_target_version'),
                                 'render_minor': props.get('drm_render_minor'),
                                 'queues': {key: props[key] for key in ('max_queues', 'num_cp_queues') if key in props}})
    data['kfd_topology'] = kfd_topology
    data['driver_parameters'] = {name: value for name in
        ('sched_policy', 'vm_update_mode', 'cwsr_enable', 'bc250_gfx_queues', 'bc250_gfx_eop_events',
         'bc250_mtype_rw', 'bc250_prt_remainder', 'bc250_va_defer_tlb_flush', 'bc250_tlb_flush_type',
         'bc250_vm_flush')
        if (value := read(Path('/sys/module/amdgpu/parameters') / name))}
    if (ttm_pages := read('/sys/module/ttm/parameters/pages_limit')):
        data['driver_parameters']['ttm.pages_limit'] = ttm_pages

    # Read-only MastaG bc250-fixes 1-6 & BC-250 variant audit (never modifies system policy)
    sys_root = Path(os.environ.get('KYTYPS5_DOCTOR_SYS_ROOT', '/sys'))
    proc_root = Path(os.environ.get('KYTYPS5_DOCTOR_PROC_ROOT', '/proc'))
    etc_root = Path(os.environ.get('KYTYPS5_DOCTOR_ETC_ROOT', '/etc'))
    min_ttl = read(sys_root / 'kernel/mm/lru_gen/min_ttl_ms')
    compact_unevict = read(proc_root / 'sys/vm/compact_unevictable_allowed')
    try:
        memlock_soft, memlock_hard = resource.getrlimit(resource.RLIMIT_MEMLOCK)
    except (OSError, ValueError):
        memlock_soft, memlock_hard = 0, 0
    memlock_ok = (memlock_hard == resource.RLIM_INFINITY) or (memlock_hard >= 64 * 1024 * 1024)
    logical_cpus = data['cpu']['available_logical_cpus']
    cpu_variant = {12: '12T (6C/12T BC-250)', 14: '14T (7C/14T BC-250)', 16: '16T (PS5-class)'}.get(
        logical_cpus, f'{logical_cpus}T')
    gov_cfg_exists = (etc_root / 'cyan-skillfish-governor-smu/config.toml').is_file() or (
        etc_root / 'cyan-skillfish-governor/config.toml').is_file()
    gov_dbus = command('busctl', '--system', 'call', 'org.freedesktop.DBus', '/org/freedesktop/DBus',
                       'org.freedesktop.DBus', 'NameHasOwner', 's', 'com.cyanskillfish.Governor')
    ksoftirqd_unit = Path('/usr/lib/systemd/system/bc250-ksoftirqd-rt.service').is_file()
    bc250_fixes = {
        'mglru_min_ttl_ms': {'value': min_ttl or 'unavailable', 'recommended': '0',
                             'ok': (min_ttl == '0') if min_ttl else None,
                             'reason': 'CachyOS defaults MGLRU min_ttl_ms=100, which can trigger premature kswapd OOM kills on 16 GiB BC-250.'},
        'compact_unevictable_allowed': {'value': compact_unevict or 'unavailable', 'recommended': '0',
                                        'ok': (compact_unevict == '0') if compact_unevict else None,
                                        'reason': 'Required so kernel compaction does not migrate mlock2 external GPU userptr ranges and evict KFD queues.'},
        'rlimit_memlock': {'soft': memlock_soft, 'hard': memlock_hard, 'ok': memlock_ok,
                           'reason': 'mlock2 external GPU ranges need >= 64 MiB hard RLIMIT_MEMLOCK (or unlimited).'},
        'bc250_ksoftirqd_rt_service': {'installed': ksoftirqd_unit,
                                       'reason': 'Only needed if KYTY_THREAD_RT=1 is enabled; default KYTY_THREAD_RT=0 does not require it.'},
        'run_host_symlink': {'present': Path('/run/host').exists()},
        'cpu_variant': cpu_variant,
        'governor': {'dbus_active': 'true' in gov_dbus.lower(), 'config_present': gov_cfg_exists},
    }
    data['bc250_fixes'] = bc250_fixes
    if min_ttl and min_ttl != '0':
        data['warnings'].append(
            f'MGLRU min_ttl_ms is {min_ttl} (recommended: 0 via bc250-fixes tmpfiles.d to avoid premature OOM kills).')
    if compact_unevict and compact_unevict != '0':
        data['warnings'].append(
            f'vm.compact_unevictable_allowed is {compact_unevict} (recommended: 0 via sysctl to protect mlock2 GPU userptr ranges).')
    if not memlock_ok:
        data['warnings'].append(
            'Hard RLIMIT_MEMLOCK is below 64 MiB; external GPU mlock2 ranges may remain unlocked.')
    if logical_cpus < 16:
        data['notes'].append(
            f'Detected {cpu_variant}; KytyPS5 HostCpus guard automatically keeps title affinity safe without 16T pinning.')
    vulkan = command('vulkaninfo', '--summary')
    data['vulkan'] = [line.strip() for line in vulkan.splitlines()
                       if re.match(r'^\s*(Vulkan Instance Version|deviceName|driverName|driverInfo|apiVersion)', line)]
    if not data['vulkan']:
        data['notes'].append('Vulkan device probe unavailable. Use host vulkaninfo --summary to check RADV.')
    data['startup_evidence'] = startup_evidence(state / 'logs')
    if not data['startup_evidence']:
        data['notes'].append('GEM_VA2, deferred TLB flushing, EOP and PRT initialization are probed by the core at game startup. No startup evidence is available.')
    data['display'] = {'wayland': bool(os.environ.get('WAYLAND_DISPLAY')), 'x11': bool(os.environ.get('DISPLAY')),
                       'gamescope': bool(os.environ.get('GAMESCOPE_WAYLAND_DISPLAY') or
                                         os.environ.get('XDG_CURRENT_DESKTOP', '').lower() == 'gamescope'),
                       'outputs': command('wlr-randr', '--json') if os.environ.get('WAYLAND_DISPLAY') else '',
                       'xrandr': command('xrandr', '--current') if os.environ.get('DISPLAY') else ''}
    if os.environ.get('DISPLAY'):
        data['display']['gamescope_hdr'] = command('xprop', '-root', 'GAMESCOPE_DISPLAY_HDR_ENABLED')
    data['audio'] = command('pactl', 'list', 'short', 'sinks') or read('/proc/asound/cards')
    zswap_helper = {'installed': Path('/run/kyty-zswap-helper/control.sock').is_socket()}
    if (BUNDLE / 'bin/kyty-zswap-lease').is_file():
        probe = command(str(BUNDLE / 'bin/kyty-zswap-lease'), '--status')
        if probe:
            try:
                zswap_helper = json.loads(probe)
            except ValueError:
                pass
    data['optional'] = {'gpu_helper': Path('/run/kyty-lodhw.sock').is_socket(),
                        'zswap_helper': zswap_helper,
                        'proton': (data_root / 'upscalers/proton/bin/wine').is_file(),
                        'qssr': (data_root / 'qssr/libScePsmlMfsr2b.prx').is_file(),
                        'hlx_fsr4': (data_root / 'upscalers/dlls/hlx/amd_fidelityfx_upscaler_vk.dll').is_file(),
                        'hlx_fsr4_full': (data_root / 'upscalers/dlls/hlx-full/amd_fidelityfx_upscaler_dx12.dll').is_file(),
                        'hlx_dlss': (data_root / 'upscalers/dlls/hlx-dlss/helixsr.dll').is_file(),
                        'lossless_import': (data_root / 'lossless/Lossless.dll').is_file()}
    data['notes'].append('SDL reports controller and audio availability in the launcher Audio & Controller settings.')
    data['ok'] = all(item['ok'] for item in data['checks'])
    return data


if __name__ == '__main__':
    data = report()
    if '--json' in sys.argv:
        print(json.dumps(data, indent=2))
    else:
        print('KytyPS5 Native BC-250 ' + data['version'])
        for item in data['checks']:
            print(('PASS ' if item['ok'] else 'FAIL ') + item['name'] + ': ' + item['detail'])
        for key in ('cpu', 'memory', 'swap', 'schedulers', 'render_devices', 'kfd_topology', 'driver_parameters',
                    'bc250_fixes', 'vulkan', 'display', 'audio', 'optional', 'startup_evidence'):
            print(key.replace('_', ' ') + ': ' + json.dumps(data[key], ensure_ascii=False))
        for warn in data['warnings']:
            print('WARN ' + warn)
        for note in data['notes']:
            print('INFO ' + note)
    sys.exit(0 if data['ok'] else 1)
