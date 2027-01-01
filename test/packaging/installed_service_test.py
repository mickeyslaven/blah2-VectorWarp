#!/usr/bin/env python3
"""Exercise installed units in a disposable container, never receiver hardware.

The positive path uses generated IQ replay. It proves installed service wiring,
not SDRplay SDK acceptance, live RF capture, or detection accuracy.
"""
import copy
import hashlib
import json
import os
from pathlib import Path
import platform
import pwd
import stat
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request


def run_as_vectorwarp(*args):
    """Match systemd's service identity transition without opening a PAM session."""
    identity = pwd.getpwnam('vectorwarp')
    return run(
        'setpriv', '--bounding-set=-all', '--inh-caps=-all', '--ambient-caps=-all',
        '--reuid', str(identity.pw_uid), '--regid', str(identity.pw_gid),
        '--init-groups', '--reset-env', '/usr/bin/python3', '-I',
        '/tmp/service_account_exec.py', 'vectorwarp', *args)


BASE = 'http://127.0.0.1:3000'
CONFIG = Path('/etc/vectorwarp/config.yml')
REPLAY = Path('/var/lib/vectorwarp/package-test-replay.blah2iq')
MISSING_REPLAY = '/var/lib/vectorwarp/package-test-missing.blah2iq'
checks = []


def run(*args, timeout=30):
    result = subprocess.run(args, text=True, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, timeout=timeout)
    assert result.returncode == 0, (args, result.returncode, result.stdout)
    return result.stdout.strip()


def request(route, method='GET', body=None, headers=None):
    supplied = {'Referer': BASE + '/display/configuration/'}
    if body is not None:
        supplied.update({'Content-Type': 'application/json', 'Origin': BASE})
    supplied.update(headers or {})
    req = urllib.request.Request(BASE + route,
        data=None if body is None else json.dumps(body).encode(),
        headers=supplied, method=method)
    try:
        response = urllib.request.urlopen(req, timeout=15)
    except urllib.error.HTTPError as error:
        response = error
    with response:
        raw = response.read()
        return response.status, json.loads(raw) if raw.startswith((b'{', b'[')) else raw.decode(), response.headers


def wait_ready():
    deadline = time.monotonic() + 40
    while time.monotonic() < deadline:
        try:
            if request('/api/system/status')[0] == 200:
                return
        except (OSError, TimeoutError):
            pass
        time.sleep(.25)
    raise AssertionError('Installed API did not become ready')


def wait_status(predicate, description, timeout=45):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        try:
            code, last, _ = request('/api/system/status')
            if code == 200 and predicate(last):
                return last
        except (OSError, TimeoutError):
            pass
        time.sleep(.25)
    raise AssertionError(f'{description}: {last}')


def intent(revision, pending=False):
    return {'If-Match': revision, 'X-VectorWarp-Intent': 'config-write-v1',
            'X-VectorWarp-Receiver-Sync': 'save-pending-v1' if pending else 'synchronize-v1'}


def verify_usb_permissions():
    """Exercise installed service accounts against vendor-style DAC permissions.

    This synthetic file test cannot verify USB hotplug, device cgroups, or RF.
    """
    rule = Path('/usr/lib/udev/rules.d/72-vectorwarp-hackrf.rules')
    distro = platform.freedesktop_os_release()['ID']
    if distro in ('debian', 'ubuntu'):
        assert not rule.exists(), 'Do not replace the vendor plugdev group on Debian/Ubuntu'
        assert 'plugdev' in run('id', '-nG', 'vectorwarp').split()
        assert 'plugdev' not in run('id', '-nG', 'vectorwarp-api').split()
        device_group = 'plugdev'
    elif distro == 'fedora':
        assert rule.is_file(), 'Fedora needs the packaged HackRF service-access rule'
        lines = [line.strip() for line in rule.read_text().splitlines()
                 if line.strip() and not line.lstrip().startswith('#')]
        assert len(lines) == 1, lines
        for selector in ('ACTION=="add"', 'SUBSYSTEM=="usb"', 'ENV{DEVTYPE}=="usb_device"',
                         'ATTR{idVendor}=="1d50"', 'ATTR{idProduct}=="6089"', 'GROUP="vectorwarp"'):
            assert selector in lines[0], (selector, lines)
        assert not any(token in lines[0] for token in ('MODE=', 'TAG=', 'RUN', 'setfacl')), lines
        device_group = 'vectorwarp'
    else:
        raise AssertionError(f'Add installed USB permission coverage for {distro}')
    group_id = int(run('getent', 'group', device_group).split(':')[2])

    def can_open(account, path, expected):
        # systemd initializes supplementary groups, just as for installed units.
        # Test actual open(O_RDWR), not root's access or a mocked SDK response.
        probe = ('import os,sys\n'
                 'try:\n fd=os.open(sys.argv[1],os.O_RDWR|os.O_CLOEXEC); os.close(fd)\n'
                 'except PermissionError:\n sys.exit(77)\n')
        result = subprocess.run([
            'systemd-run', '--quiet', '--wait', '--collect', '--pipe',
            '-p', f'User={account}', '-p', f'Group={run("id", "-gn", account)}',
            '-p', 'NoNewPrivileges=yes', '-p', 'CapabilityBoundingSet=',
            'python3', '-c', probe, str(path)], text=True, capture_output=True, timeout=20)
        assert result.returncode == expected, (account, expected, result.returncode,
                                               result.stdout, result.stderr)

    with tempfile.TemporaryDirectory(prefix='vectorwarp-usb-permissions-', dir='/run') as folder:
        os.chmod(folder, 0o755)
        fixture = Path(folder) / 'synthetic-device'
        fixture.touch()
        os.chown(fixture, 0, 0)
        os.chmod(fixture, 0o660)
        can_open('vectorwarp', fixture, 77)
        can_open('vectorwarp-api', fixture, 77)
        os.chown(fixture, 0, group_id)
        can_open('vectorwarp', fixture, 0)
        can_open('vectorwarp-api', fixture, 77)
        can_open('nobody', fixture, 77)
        assert stat.S_IMODE(fixture.stat().st_mode) == 0o660
    checks.append(f'installed processor can open mode0660 {device_group} fixture; API and unrelated users cannot (synthetic DAC test, no USB hardware)')


def wait_restart_result(expected_result, timeout=15):
    deadline = time.monotonic() + timeout
    state = ''
    while time.monotonic() < deadline:
        state = run('systemctl', 'show', '-p', 'ActiveState', '--value', 'vectorwarp-restart.service')
        if state in ('inactive', 'failed'):
            break
        time.sleep(.1)
    result = run('systemctl', 'show', '-p', 'Result', '--value', 'vectorwarp-restart.service')
    assert state in ('inactive', 'failed') and result == expected_result, (state, result, expected_result)


def restart_replay(replay_file, *, expect_processor_failure=False):
    previous = wait_status(lambda item: item['restart']['state'] not in ('running', 'scheduled'),
                           'Previous restart did not settle')
    code, current, headers = request('/api/config')
    assert code == 200 and current['capture']['replay']['state'] is True
    changed = copy.deepcopy(current)
    changed['capture']['replay']['file'] = replay_file
    changed['capture']['replay']['loop'] = replay_file == str(REPLAY)
    previous_frame = previous.get('lastFrameAt') or 0
    code, result, _ = request('/api/config?restart=true', 'PUT', changed,
                              intent(headers['ETag']))
    assert code == 200 and result['restarting'] and result['receiverSync']['acceptance']['mode'] == 'replay', (code, result)
    assert result['receiverSync']['acceptance']['physicalReceiverVerified'] is False
    status = wait_status(lambda item: item['serverId'] != previous['serverId'] and
                         item['loadedRevision'] == result['revision'] and
                         item['restart']['state'] in ('command-complete', 'failed'),
                         'Installed API did not rotate and load the requested replay configuration', 90)
    if expect_processor_failure:
        assert status['restart']['state'] == 'failed', status
        wait_restart_result('exit-code')
    else:
        assert status['restart']['state'] == 'command-complete', status
        wait_restart_result('success')
    return result, status, previous_frame


def verify_replay():
    assert REPLAY.is_file() and os.geteuid() == 0 and Path('/run/.containerenv').exists()
    assert Path('/proc/1/comm').read_text().strip() == 'systemd'
    assert not Path('/usr/local/lib/libsdrplay_api.so').exists()
    status = wait_status(lambda item: item['processorFresh'] and
                         item['processor']['input'] == 'replay' and
                         item['processor']['state'] in ('playing', 'draining', 'complete') and
                         (item['processor']['state'] == 'complete' or item['radar'] == 'receiving') and
                         item['lastFrameAt'],
                         'Browser-applied replay did not produce fresh installed-service frames')
    api_pid = int(run('systemctl', 'show', '-p', 'MainPID', '--value', 'vectorwarp-api.service'))
    assert api_pid > 0 and 'NoNewPrivs:\t1' in Path(f'/proc/{api_pid}/status').read_text()
    assert run('systemctl', 'show', '-p', 'User', '--value', 'vectorwarp-api.service') == 'vectorwarp-api'
    wait_restart_result('success')
    pid = int(run('systemctl', 'show', '-p', 'MainPID', '--value', 'vectorwarp-processor.service'))
    assert pid > 0 and run('systemctl', 'show', '-p', 'ActiveState', '--value', 'vectorwarp-processor.service') == 'active'
    assert run('systemctl', 'show', '-p', 'User', '--value', 'vectorwarp-processor.service') == 'vectorwarp'
    identity = Path(f'/proc/{pid}/status').read_text()
    assert 'NoNewPrivs:\t1' in identity
    assert int(next(line.split()[1] for line in identity.splitlines() if line.startswith('Uid:'))) == int(
        run('id', '-u', 'vectorwarp'))
    checks.append('browser Apply started the installed non-root NNP processor and produced synthetic replay frames')

    assert not Path(MISSING_REPLAY).exists(), 'Missing-file negative control must truly be absent'
    _, failed_start, _ = restart_replay(MISSING_REPLAY, expect_processor_failure=True)
    failed = wait_status(lambda item: item['processorFresh'] and
                         item['processor']['state'] == 'error' and
                         'Cannot open replay file' in item['processor']['error'],
                         'Missing replay file error was not visible through installed API', 30)
    assert failed['serverId'] == failed_start['serverId']
    assert failed['radar'] == 'no-data' and failed['lastFrameAt'] is None, failed
    time.sleep(2)
    stale = request('/api/system/status')[1]
    assert stale['serverId'] == failed_start['serverId'] and stale['lastFrameAt'] is None and stale['radar'] == 'no-data', stale
    checks.append('missing replay file reports a processor error without reusing pre-restart frames')

    _, restored, previous_frame = restart_replay(str(REPLAY))
    recovered = wait_status(lambda item: item['serverId'] == restored['serverId'] and
                            item['processorFresh'] and item['processor']['state'] == 'playing' and
                            item['radar'] == 'receiving' and item['lastFrameAt'] and
                            item['lastFrameAt'] > previous_frame,
                            'Restored replay did not produce new frames', 45)
    assert recovered['processor']['file'] == str(REPLAY)
    checks.append('corrected replay file recovers through a second installed restart with new frames')

    # Real systemd NetworkIQ lifecycle: waiting for GNU Radio sender, vectorwarp status
    # Heimdall condition-skip UX, watchdog waiting-for-sender exemption, and packaged
    # blah2-iq-send vwiq:// live ingest + disconnect, then restore running replay for reinstall tests.
    verify_network_iq(recovered)
    print(json.dumps({'passed': checks, 'hardwareTested': False, 'sdkInstalled': False,
                      'input': 'synthetic BLAH2IQ replay + loopback NetworkIQ vwiq', 'recoveredRevision': recovered['loadedRevision']}, indent=2))


def verify_network_iq(replay_status):
    code, saved_replay, headers = request('/api/config')
    assert code == 200 and saved_replay['capture']['replay']['state'] is True
    _, capabilities, _ = request('/api/config/capabilities')
    profiles = {item['type']: item for item in capabilities['deviceProfiles']}
    net_profile = profiles['NetworkIQ']

    def apply_config(candidate, description):
        previous = wait_status(lambda item: item['restart']['state'] not in ('running', 'scheduled'),
                               'Previous restart did not settle before ' + description)
        # Rapid sequential test restarts within StartLimitIntervalSec=30s would
        # otherwise trip StartLimitBurst=5 on vectorwarp-api.service.
        subprocess.run(['systemctl', 'reset-failed', 'vectorwarp-api.service',
                        'vectorwarp-processor.service', 'vectorwarp-heimdall.service'],
                       check=False, timeout=10)
        _, _, hdrs = request('/api/config')
        code, result, _ = request('/api/config?restart=true', 'PUT', candidate, intent(hdrs['ETag']))
        assert code == 200 and result['restarting'], (description, code, result)
        status = wait_status(lambda item: item['serverId'] != previous['serverId'] and
                             item['loadedRevision'] == result['revision'] and
                             item['restart']['state'] in ('idle', 'command-complete', 'failed'),
                             f'Installed API did not apply {description}', 90)
        assert status['restart']['state'] in ('idle', 'command-complete'), status
        wait_restart_result('success')
        return result, status

    net_cfg = copy.deepcopy(saved_replay)
    net_cfg['capture']['replay']['state'] = False
    net_cfg['capture']['device'] = copy.deepcopy(net_profile['device'])
    net_cfg['capture']['device']['endpoint'] = 'gnuradio://127.0.0.1:5555'
    apply_config(net_cfg, 'live NetworkIQ gnuradio:// waiting')
    waiting = wait_status(lambda item: item['processorFresh'] and
                          item['processor']['input'] == 'live' and
                          item['processor']['receiver'] == 'NetworkIQ' and
                          item['processor']['state'] == 'live' and
                          item['processor'].get('receiverHealth', {}).get('receiving') is False and
                          item['processor']['receiverHealth'].get('format') == 'gnuradio',
                          'Installed NetworkIQ processor did not enter waiting-for-sender state', 45)
    assert waiting['lastFrameAt'] is None and waiting['radar'] == 'no-data', waiting
    pid_before = int(run('systemctl', 'show', '-p', 'MainPID', '--value', 'vectorwarp-processor.service'))
    assert pid_before > 0
    assert run('systemctl', 'show', '-p', 'ActiveState', '--value', 'vectorwarp-heimdall.service') == 'inactive'
    assert run('systemctl', 'show', '-p', 'Result', '--value', 'vectorwarp-heimdall.service') == 'exec-condition'
    status_proc = subprocess.run(['/usr/bin/vectorwarp', 'status'], text=True,
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
    assert 'used only for local KrakenSDR; skipped by start condition' in status_proc.stdout, status_proc.stdout
    assert 'share/heimdall/service.py' not in status_proc.stdout, status_proc.stdout
    checks.append('installed NetworkIQ starts waiting cleanly and vectorwarp status suppresses condition-skipped Heimdall noise')

    watchdog_state = Path('/var/lib/vectorwarp-api/health-watchdog.json')
    run('systemctl', 'start', 'vectorwarp-health-watchdog.service')
    wd1 = json.loads(watchdog_state.read_text())
    assert wd1.get('status') == 'waiting-for-sender', wd1
    assert wd1.get('lastProbeReason') == 'network-iq-waiting-for-sender', wd1
    # Backdate watchdog state atomically past startupGraceMs + staleAfterMs and run again: PID must survive.
    wd1['processorSeenAt'] = int(time.time() * 1000) - 240000
    wd1['lastProbeAt'] = int(time.time() * 1000) - 60000
    wd_tmp = watchdog_state.with_name(f'.health-watchdog.{os.getpid()}.tmp')
    wd_tmp.write_text(json.dumps(wd1))
    os.replace(wd_tmp, watchdog_state)
    run('systemctl', 'start', 'vectorwarp-health-watchdog.service')
    pid_after = int(run('systemctl', 'show', '-p', 'MainPID', '--value', 'vectorwarp-processor.service'))
    assert pid_after == pid_before, (pid_before, pid_after)
    wd2 = json.loads(watchdog_state.read_text())
    assert wd2.get('status') == 'waiting-for-sender', wd2
    checks.append('installed health watchdog preserves waiting NetworkIQ processor past grace window')

    vwiq_cfg = copy.deepcopy(net_cfg)
    vwiq_cfg['capture']['device']['endpoint'] = 'vwiq://127.0.0.1:5555/pkgtest'
    # Browser replay sets cpi=0.02s (50 CPIs/s) with buffer=2 (40 ms IQ ring) at
    # 2 MS/s, which overflows the live NetworkIQ queue on 2-vCPU ARM64 runners.
    # Use a realistic live loopback rate, CPI, and buffer headroom for vwiq://.
    vwiq_cfg['capture']['fs'] = min(int(vwiq_cfg['capture'].get('fs', 500000)), 500000)
    vwiq_data = vwiq_cfg.setdefault('process', {}).setdefault('data', {})
    vwiq_data['cpi'] = max(float(vwiq_data.get('cpi', 0.2)), 0.2)
    vwiq_data['buffer'] = max(int(vwiq_data.get('buffer', 4)), 4)
    apply_config(vwiq_cfg, 'live NetworkIQ vwiq:// streaming')
    wait_status(lambda item: item['processorFresh'] and
                item['processor']['receiver'] == 'NetworkIQ' and
                item['processor']['state'] == 'live' and
                item['processor'].get('receiverHealth', {}).get('format') == 'vwiq',
                'Installed NetworkIQ processor did not bind vwiq:// endpoint', 45)
    sys.path.insert(0, '/tmp')
    from processor_replay_test import write_blah2iq
    with tempfile.TemporaryDirectory(prefix='vectorwarp-vwiq-sender-') as tmp:
        cpi_sec = float(vwiq_cfg.get('process', {}).get('data', {}).get('cpi', 0.5))
        vwiq_frames = max(150, int(round(max(3.0, 4.0 * cpi_sec) / 0.02)))
        vwiq_replay = Path(tmp) / 'vwiq-stream.blah2iq'
        write_blah2iq(vwiq_replay, 2, int(vwiq_cfg['capture']['fs']), int(vwiq_cfg['capture']['fc']),
                      frames=vwiq_frames)
        sender_cfg = Path(tmp) / 'sender.yml'
        sender_cfg.write_text(json.dumps({
            'capture': {
                'fs': int(vwiq_cfg['capture']['fs']),
                'fc': int(vwiq_cfg['capture']['fc']),
                'device': {'type': 'Usrp'},
                'replay': {'state': True, 'file': str(vwiq_replay), 'loop': True},
            }
        }))
        sender = subprocess.Popen(
            ['/opt/vectorwarp/current/bin/blah2-iq-send', str(sender_cfg), 'vwiq://127.0.0.1:5555/pkgtest'],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            live = wait_status(lambda item: item['processorFresh'] and
                               item['processor']['receiver'] == 'NetworkIQ' and
                               item['processor'].get('receiverHealth', {}).get('receiving') is True and
                               item['radar'] in ('receiving', 'degraded') and
                               item['lastFrameAt'] is not None,
                               'Packaged blah2-iq-send did not stream frames into installed NetworkIQ processor', 45)
            assert live['processor']['receiverHealth']['station'] == 'pkgtest', live
        finally:
            sender.terminate()
            try:
                sender.wait(timeout=10)
            except subprocess.TimeoutExpired:
                sender.kill()
                sender.wait(timeout=5)
    wait_status(lambda item: item['processorFresh'] and
                item['processor']['receiver'] == 'NetworkIQ' and
                item['processor']['state'] == 'live' and
                item['processor'].get('receiverHealth', {}).get('receiving') is False,
                'Installed NetworkIQ processor did not return to waiting after sender stop', 20)
    checks.append('packaged blah2-iq-send streams live vwiq:// IQ into installed systemd NetworkIQ processor and recovers cleanly on disconnect')

    # Restore running synthetic replay so downstream --running-replay upgrade test keeps its precondition.
    apply_config(saved_replay, 'restore synthetic replay after NetworkIQ verification')
    restored = wait_status(lambda item: item['processorFresh'] and
                           item['processor']['input'] == 'replay' and
                           item['processor']['state'] == 'playing' and
                           item['radar'] == 'receiving' and
                           item['lastFrameAt'] is not None,
                           'Restored synthetic replay after NetworkIQ did not resume frames', 45)
    assert restored['processor']['file'] == str(REPLAY)
    checks.append('synthetic replay restored cleanly after live NetworkIQ verification')


def main():
    assert os.geteuid() == 0 and Path('/run/.containerenv').exists(), \
        'Run only in the disposable package-test container; never on a user host'
    assert Path('/proc/1/comm').read_text().strip() == 'systemd'
    assert not Path('/usr/local/lib/libsdrplay_api.so').exists(), 'Fresh test must not contain a vendor SDK'
    assert run('systemctl', 'show', '-p', 'ActiveState', '--value', 'vectorwarp-processor.service') == 'inactive'
    verify_usb_permissions()
    run('systemctl', 'start', 'vectorwarp-api.service', 'vectorwarp-receiver.socket')
    wait_ready()
    pid = run('systemctl', 'show', '-p', 'MainPID', '--value', 'vectorwarp-api.service')
    identity = Path(f'/proc/{pid}/status').read_text()
    assert 'NoNewPrivs:\t1' in identity, 'API must explicitly retain NoNewPrivileges under systemd'
    assert run('systemctl', 'show', '-p', 'User', '--value', 'vectorwarp-api.service') == 'vectorwarp-api'
    for key, expected in [('PrivateDevices', 'yes'), ('ProtectSystem', 'strict')]:
        assert run('systemctl', 'show', '-p', key, '--value', 'vectorwarp-api.service') == expected
    checks.append('installed API starts with its real service identity and sandbox')

    _, capabilities, _ = request('/api/config/capabilities')
    assert capabilities['editable'] and capabilities['restartAvailable'] and capabilities['setupRequired']
    assert capabilities['configPath'] == str(CONFIG)
    assert request('/display/configuration/')[0] == 200
    assert request('/js/config_ui.js')[0] == 200
    checks.append('installed config is editable and web assets are served')

    adapters = json.loads(run('/opt/vectorwarp/current/bin/blah2', '--receiver-status'))
    assert adapters['hardwareProbed'] is False
    for item in adapters['receivers']:
        if item['receiver'] in ('Kraken', 'Usrp', 'HackRF', 'NetworkIQ'):
            assert item['compiled'] and item['moduleLoadable'], item
    checks.append('packaged open receiver adapters load without the SDRplay SDK')

    before = hashlib.sha256(CONFIG.read_bytes()).hexdigest()
    _, neutral_config, headers = request('/api/config')
    revision = headers['ETag']
    assert neutral_config['capture']['device']['type'] == 'Unconfigured', \
        'Fresh packages must not silently select receiver hardware'
    profiles = {item['type']: item for item in capabilities['deviceProfiles']}
    assert set(profiles) == {'Kraken', 'RspDuo', 'Usrp', 'HackRF', 'Cr8', 'NetworkIQ'}
    config = copy.deepcopy(neutral_config)
    rspduo = profiles['RspDuo']
    config['capture']['fs'] = rspduo['sampleRate']
    config['capture']['device'] = copy.deepcopy(rspduo['device'])
    for key, value in rspduo.get('process', {}).items():
        config['process'][key] = copy.deepcopy(value)
    path_candidate = copy.deepcopy(config)
    path_candidate['save']['path'] = '/srv/vectorwarp-recordings/'
    code, result, _ = request('/api/config/validate', 'POST', path_candidate)
    assert code == 422 and any('packaged Linux service' in error for error in result['errors']), result
    for hidden in ('/home/operator/replay.blah2iq', '/tmp/replay.blah2iq'):
        path_candidate = copy.deepcopy(config)
        path_candidate['capture']['replay']['file'] = hidden
        code, result, _ = request('/api/config/validate', 'POST', path_candidate)
        assert code == 422 and any('service sandbox' in error for error in result['errors']), result
    path_candidate = copy.deepcopy(config)
    path_candidate['capture']['replay']['file'] = '/srv/radar/readable-replay.blah2iq'
    assert request('/api/config/validate', 'POST', path_candidate)[0] == 200
    checks.append('Linux service validation matches recording write and replay visibility sandboxes')
    write_intent = intent(revision)
    invalid = json.loads(json.dumps(config))
    invalid['capture']['fs'] = 0
    code, result, _ = request('/api/config?restart=true', 'PUT', invalid, write_intent)
    assert code == 422 and result['errors'], (code, result)
    code, result, _ = request('/api/config?restart=true', 'PUT', config, write_intent)
    assert code == 422 and result['code'] == 'SDRPLAY_LOCAL_BUILD_REQUIRED', (code, result)
    code, result, _ = request('/api/sdrplay-build')
    assert code == 200 and result['ok'] is False and 'SDRplay' in result['reason'], (code, result)
    code, result, _ = request('/api/sdrplay-build', 'POST', {},
                              {'X-VectorWarp-Intent': 'sdrplay-local-build-v1'})
    assert code == 409 and result['errors'], (code, result)
    assert hashlib.sha256(CONFIG.read_bytes()).hexdigest() == before
    checks.append('invalid settings and missing SDK fail visibly without altering config or downloading software')

    for origin in ('http://127.0.0.1:3001', 'https://127.0.0.1:3000', 'https://invalid.example'):
        code, _, _ = request('/api/config?restart=true', 'PUT', config, write_intent | {'Origin': origin})
        assert code == 403, (origin, code)
    for forbidden in ({'Origin': ''}, {'Host': 'untrusted.invalid:3000'}, {'X-VectorWarp-Intent': ''}):
        code, _, _ = request('/api/config?restart=true', 'PUT', config, write_intent | forbidden)
        assert code == 403, (forbidden, code)
    assert request('/capture/toggle')[0] in (404, 405)
    assert hashlib.sha256(CONFIG.read_bytes()).hexdigest() == before
    checks.append('foreign origins and legacy GET cannot change settings or recording')

    # Genuine API-identity -> Unix broker -> installed restart service. The
    # neutral first-run config is a bounded web-only no-op: restart completes,
    # setup remains required, and the processor never starts.
    run('systemd-run', '--quiet', '--wait', '--collect', '--pipe',
        '--unit=vectorwarp-package-test-request', '-p', 'User=vectorwarp-api',
        '-p', 'Group=vectorwarp-api', '-p', 'NoNewPrivileges=yes',
        '/opt/vectorwarp/libexec/vectorwarp-receiver-helper', 'request-restart')
    deadline = time.monotonic() + 45
    while time.monotonic() < deadline:
        state = run('systemctl', 'show', '-p', 'ActiveState', '--value', 'vectorwarp-restart.service')
        if state == 'inactive':
            break
        time.sleep(.25)
    assert state == 'inactive', 'Neutral first-run restart must finish without hanging'
    wait_ready()
    _, status, _ = request('/api/system/status')
    assert status['setupRequired'] is True, status
    assert run('systemctl', 'show', '-p', 'ActiveState', '--value', 'vectorwarp-processor.service') == 'inactive'
    checks.append('NNP broker reaches real restart unit; neutral setup stays web-only and bounded')

    # The package must retain every receiver as a valid pending/replay choice,
    # even though no SDK or hardware is installed. Pending is disk-only: it must
    # not start the processor or claim any receiver was configured.
    for receiver in ('Kraken', 'RspDuo', 'Usrp', 'HackRF', 'NetworkIQ'):
        code, current, headers = request('/api/config')
        assert code == 200
        profile = profiles[receiver]
        changed = copy.deepcopy(current)
        changed['capture']['fs'] = profile['sampleRate']
        changed['capture']['device'] = copy.deepcopy(profile['device'])
        if receiver == 'HackRF':
            # Packaged defaults are instructional placeholders, not legal
            # serial numbers. Use explicit valid-but-absent replay identities.
            changed['capture']['device']['serial'] = ['0001', '0002']
        changed['capture']['replay']['state'] = True
        for key in ('performance', 'reference_synthesis'):
            if key in profile.get('process', {}):
                changed['process'][key] = copy.deepcopy(profile['process'][key])
            else:
                changed['process'].pop(key, None)
        changed['process']['performance']['acceleration'] = current['process']['performance']['acceleration']
        code, result, _ = request('/api/config?mode=pending&restart=false', 'PUT', changed,
                                  intent(headers['ETag'], pending=True))
        assert code == 200 and result['receiverSync']['status'] == 'saved-pending', (receiver, code, result)
        assert result['receiverSync']['hardwareVerified'] is False and result['restarting'] is False
        assert request('/api/config')[1]['capture']['device']['type'] == receiver
        assert run('systemctl', 'show', '-p', 'ActiveState', '--value', 'vectorwarp-processor.service') == 'inactive'
    code, _, headers = request('/api/config')
    assert code == 200
    code, result, _ = request('/api/config?mode=pending&restart=false', 'PUT', config,
                              intent(headers['ETag'], pending=True))
    assert code == 200 and result['config']['capture']['device']['type'] == 'RspDuo'
    checks.append('all five receiver profiles persist as pending/replay without opening hardware')

    # Reuse the same deterministic BLAH2IQ writer as the direct replay suite.
    # This is synthetic input, not a claim about live RF or vendor SDK behavior.
    sys.path.insert(0, '/tmp')
    from processor_replay_test import write_blah2iq
    write_blah2iq(REPLAY, 2, config['capture']['fs'], config['capture']['fc'], frames=4)
    REPLAY.chmod(0o644)
    run_as_vectorwarp('/usr/bin/test', '-r', str(REPLAY))
    checks.append('completed, deterministic two-channel synthetic IQ is readable by the installed processor')
    print(json.dumps({'passed': checks, 'hardwareTested': False, 'sdkInstalled': False}, indent=2))


if __name__ == '__main__':
    try:
        if len(sys.argv) == 2 and sys.argv[1] == '--verify-replay':
            verify_replay()
        elif len(sys.argv) == 1:
            main()
        else:
            raise SystemExit('usage: installed_service_test.py [--verify-replay]')
    except Exception:
        subprocess.run(['journalctl', '--no-pager', '-n', '100', '-u', 'vectorwarp-api.service',
                        '-u', 'vectorwarp-receiver.service', '-u', 'vectorwarp-restart.service',
                        '-u', 'vectorwarp-health-watchdog.service', '-u', 'vectorwarp-health-watchdog.timer'])
        raise
