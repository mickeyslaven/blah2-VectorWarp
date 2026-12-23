#!/usr/bin/env python3
"""Offline maintainer-hook regression; replaces runtime paths and systemctl."""
import os
import fcntl
from pathlib import Path
import subprocess
import shutil
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]


class UpgradeHookTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='vectorwarp-upgrade-test-')
        self.addCleanup(self.temporary.cleanup)
        self.base = Path(self.temporary.name)
        self.tools = self.base / 'tools'
        self.tools.mkdir()
        self.systemd = self.base / 'systemd'
        self.systemd.mkdir()
        self.state = self.base / 'upgrade.state'
        self.socket_unit = self.base / 'vectorwarp-receiver.socket'
        self.package_prefix = self.base / 'opt-vectorwarp'
        shutil.copy2(ROOT / 'contrib/systemd/vectorwarp-receiver.socket', self.socket_unit)
        self.log = self.base / 'calls.log'
        systemctl = self.tools / 'systemctl'
        systemctl.write_text('''#!/bin/sh
printf '%s\\n' "$*" >>"$UPGRADE_TEST_LOG"
case "$1" in
  show)
    case "$2:$4" in
      --property=ActiveState:vectorwarp-api.service)
        if [ -f "$API_STATE_FILE" ]; then cat "$API_STATE_FILE"; else echo "${API_STATE:-inactive}"; fi ;;
      --property=ActiveState:vectorwarp-processor.service)
        if [ -f "${PROCESSOR_STATES_FILE:-}" ]; then
          IFS= read -r state < "$PROCESSOR_STATES_FILE" || state=inactive
          tail -n +2 "$PROCESSOR_STATES_FILE" > "$PROCESSOR_STATES_FILE.next"
          if [ -s "$PROCESSOR_STATES_FILE.next" ]; then
            mv "$PROCESSOR_STATES_FILE.next" "$PROCESSOR_STATES_FILE"
          else
            rm -f "$PROCESSOR_STATES_FILE.next"
          fi
          echo "$state"
        else
          echo "${PROCESSOR_STATE:-inactive}"
        fi ;;
      --property=ActiveState:vectorwarp-receiver.socket)
        if [ -f "$SOCKET_STATE_FILE" ]; then cat "$SOCKET_STATE_FILE"; else echo "${SOCKET_STATE:-inactive}"; fi ;;
      --property=ActiveState:vectorwarp-receiver.service)
        if [ "${BROKER_RACE:-0}" = 1 ] && [ -f "$SOCKET_STATE_FILE" ]; then echo active;
        else echo "${BROKER_STATE:-inactive}"; fi ;;
      --property=ActiveState:vectorwarp-restart.service)
        if [ -f "${RESTART_STATE_FILE:-}" ]; then cat "$RESTART_STATE_FILE"; else echo "${RESTART_STATE:-inactive}"; fi ;;
      --property=ActiveState:vectorwarp-sdrplay-build.service) echo "${BUILD_STATE:-inactive}" ;;
      --property=ActiveState:vectorwarp-kraken-build.service) echo "${KRAKEN_BUILD_STATE:-inactive}" ;;
      --property=ActiveState:vectorwarp-heimdall.service) echo "${HEIMDALL_STATE:-inactive}" ;;
      --property=ActiveState:vectorwarp-health-watchdog.timer)
        if [ -f "$WATCHDOG_TIMER_STATE_FILE" ]; then cat "$WATCHDOG_TIMER_STATE_FILE"; else echo "${WATCHDOG_TIMER_STATE:-inactive}"; fi ;;
      --property=ActiveState:vectorwarp-health-watchdog.service)
        if [ -f "$WATCHDOG_STATE_FILE" ]; then cat "$WATCHDOG_STATE_FILE"; else echo "${WATCHDOG_STATE:-inactive}"; fi ;;
      --property=LoadState:vectorwarp-health-watchdog.timer|--property=LoadState:vectorwarp-health-watchdog.service)
        echo "${WATCHDOG_LOAD_STATE:-loaded}" ;;
      --property=LoadState:*) echo loaded ;;
      --property=Job:*) echo "${JOB_STATE:-}" ;;
      --property=MainPID:*)
        if [ "$4" = "${NONZERO_PID_UNIT:-}" ]; then echo 456; else echo "${MAIN_PID:-0}"; fi ;;
      --property=FragmentPath:vectorwarp-receiver.socket) echo "$SOCKET_UNIT" ;;
      --property=DropInPaths:vectorwarp-receiver.socket) echo ;;
      --property=NeedDaemonReload:vectorwarp-receiver.socket) echo no ;;
      *) exit 9 ;;
    esac ;;
  start)
    if [ "$2" = vectorwarp-api.service ]; then
      test -f "$PRESERVE_CONFIG_FILE" || exit 10
      printf 'preserve-config=%s\n' "$(cat "$PRESERVE_CONFIG_FILE")" >>"$UPGRADE_TEST_LOG"
    fi
    [ "$2" != "${FAIL_START:-none}" ] ;;
  stop)
    shift
    for target in "$@"; do
      case "$target" in
        vectorwarp-health-watchdog.timer|vectorwarp-health-watchdog.service)
          [ "${WATCHDOG_LOAD_STATE:-loaded}" != not-found ] || exit 5 ;;
      esac
      [ "$target" != "${FAIL_STOP:-none}" ] || exit 1
      if [ "$target" = vectorwarp-api.service ] && [ "${KEEP_API_ACTIVE:-0}" != 1 ]; then
        echo inactive > "$API_STATE_FILE"
      fi
      if [ "$target" = vectorwarp-health-watchdog.timer ] && [ "${KEEP_WATCHDOG_TIMER_ACTIVE:-0}" != 1 ]; then
        echo inactive > "$WATCHDOG_TIMER_STATE_FILE"
      fi
      if [ "$target" = vectorwarp-health-watchdog.service ] && [ "${KEEP_WATCHDOG_ACTIVE:-0}" != 1 ]; then
        echo inactive > "$WATCHDOG_STATE_FILE"
      fi
    done ;;
  daemon-reload|is-active) exit 0 ;;
  --job-mode=ignore-dependencies)
    case "$*" in
      '--job-mode=ignore-dependencies --no-block stop vectorwarp-receiver.socket')
        echo inactive > "$SOCKET_STATE_FILE" ;;
      '--job-mode=ignore-dependencies start vectorwarp-api.service')
        [ "${FAIL_START:-none}" != vectorwarp-api.service ] || exit 1
        if [ -f "$PRESERVE_CONFIG_FILE" ]; then
          printf 'preserve-config=%s\n' "$(cat "$PRESERVE_CONFIG_FILE")" >>"$UPGRADE_TEST_LOG"
        fi
        printf 'api-start=success\n' >>"$UPGRADE_TEST_LOG" ;;
      *) exit 9 ;;
    esac ;;
  *) exit 9 ;;
esac
''')
        systemctl.chmod(0o755)
        node = self.tools / 'node'
        node.write_text('#!/bin/sh\nprintf "node %s\\n" "$*" >>"$UPGRADE_TEST_LOG"\n'
                        '[ "${NODE_DELAY:-0}" = 0 ] || sleep "$NODE_DELAY"\n'
                        '[ "${FAIL_NODE:-0}" != 1 ]\n')
        node.chmod(0o755)
        sleep_cmd = self.tools / 'sleep'
        sleep_cmd.write_text('#!/bin/sh\n[ "${FAST_SLEEP:-0}" = 1 ] && exit 0\nexec /bin/sleep "$@"\n')
        sleep_cmd.chmod(0o755)
        cohort = self.tools / 'cohort-check.py'
        cohort.write_text('import os, sys\n'
                          'with open(os.environ["UPGRADE_TEST_LOG"], "a") as stream: stream.write("cohort-preflight\\n")\n'
                          'sys.exit(int(os.environ.get("FAIL_COHORT", "0")))\n')
        self.env = os.environ | {'PATH': f'{self.tools}:{os.environ["PATH"]}',
                                 'UPGRADE_TEST_LOG': str(self.log),
                                 'SOCKET_UNIT': str(self.socket_unit),
                                 'API_STATE_FILE': str(self.base / 'api.state'),
                                 'SOCKET_STATE_FILE': str(self.base / 'socket.state'),
                                 'WATCHDOG_TIMER_STATE_FILE': str(self.base / 'watchdog-timer.state'),
                                 'WATCHDOG_STATE_FILE': str(self.base / 'watchdog.state'),
                                 'PRESERVE_CONFIG_FILE': str(self.base / 'preserve-config.env')}

    def script(self, relative, prefix='/opt/vectorwarp'):
        source = (ROOT / relative).read_text()
        source = source.replace('@PREFIX@', prefix)
        source = source.replace('/run/systemd/system', str(self.systemd))
        source = source.replace('/run/vectorwarp-manual-stop.', str(self.base / 'manual-stop.'))
        source = source.replace('/run/vectorwarp-package-upgrade.state', str(self.state))
        source = source.replace('/run/vectorwarp-package-upgrade.lock', str(self.base / 'upgrade.lock'))
        source = source.replace('/run/vectorwarp-api-preserve-config.env',
                                str(self.base / 'preserve-config.env'))
        source = source.replace('/usr/lib/systemd/system/vectorwarp-receiver.socket', str(self.socket_unit))
        source = source.replace('/opt/vectorwarp/runtime/node/bin/node', str(self.tools / 'node'))
        source = source.replace('/opt/vectorwarp/libexec/vectorwarp-cohort-check', str(self.tools / 'cohort-check.py'))
        source = source.replace('/opt/vectorwarp', str(self.package_prefix))
        script = self.base / Path(relative).name
        script.write_text(source)
        script.chmod(0o755)
        return script

    def call(self, script, *args, **state):
        for stale in ('api.state', 'socket.state', 'watchdog-timer.state', 'watchdog.state'):
            (self.base / stale).unlink(missing_ok=True)
        env = self.env | state
        return subprocess.run(['sh', str(script), *args], env=env, text=True,
                              capture_output=True, check=False, timeout=5)

    def postinst_upgrade_branch(self):
        """Exercise the production postinst upgrade branch without first-install setup."""
        source = (ROOT / 'packaging/deb/postinst').read_text()
        source = source.split('if [ "$1" = configure ] && [ -d /run/systemd/system ]; then', 1)[1]
        source = source.split('# First configure only:', 1)[0]
        source = 'set -e\nif [ "$1" = configure ] && [ -d /run/systemd/system ]; then' + source
        source = source.replace('/run/systemd/system', str(self.systemd))
        source = source.replace('/run/vectorwarp-package-upgrade.state', str(self.state))
        source = source.replace('/opt/vectorwarp/libexec/vectorwarp-activate-upgrade',
                                str(self.tools / 'activate-upgrade'))
        script = self.base / 'postinst-upgrade-branch'
        script.write_text(source)
        script.chmod(0o755)
        return script

    def test_upgrade_quiesces_own_active_units_and_preserves_stopped_processor(self):
        pre = self.script('packaging/deb/preinst')
        result = self.call(pre, 'upgrade', '0.1.6', API_STATE='active', SOCKET_STATE='active',
                           WATCHDOG_TIMER_STATE='active')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.state.read_text(), 'api=1\nprocessor=0\nsocket=1\nbroker=0\n')
        calls = self.log.read_text().splitlines()
        self.assertIn('stop vectorwarp-health-watchdog.timer', calls)
        self.assertIn('stop vectorwarp-health-watchdog.service', calls)
        self.assertIn('stop vectorwarp-api.service', calls)
        self.assertLess(calls.index('stop vectorwarp-health-watchdog.timer'),
                        calls.index('stop vectorwarp-health-watchdog.service'))
        self.assertLess(calls.index('stop vectorwarp-health-watchdog.service'),
                        calls.index('stop vectorwarp-api.service'))
        self.assertIn('stop vectorwarp-receiver.service vectorwarp-receiver.socket vectorwarp-processor.service', calls)
        self.assertFalse(any('sdrplay_apiService' in call or 'krakensdr' in call for call in calls))

    def test_preflight_rejects_active_or_queued_build_before_stopping_anything(self):
        pre = self.script('packaging/deb/preinst')
        for state in ({'BUILD_STATE': 'active'}, {'JOB_STATE': '123'}):
            with self.subTest(state=state):
                self.log.unlink(missing_ok=True)
                result = self.call(pre, '2', API_STATE='active', **state)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(self.state.exists())
                self.assertFalse(any(line.startswith('stop ') for line in self.log.read_text().splitlines()))

    def test_pre_unpack_abort_restores_api_without_reviving_stopped_processor(self):
        pre = self.script('packaging/deb/preinst')
        result = self.call(pre, 'upgrade', '0.1.6', API_STATE='active',
                           FAIL_STOP='vectorwarp-receiver.service')
        self.assertNotEqual(result.returncode, 0)
        calls = self.log.read_text().splitlines()
        self.assertIn('--job-mode=ignore-dependencies start vectorwarp-api.service', calls)
        self.assertIn('api-start=success', calls)
        self.assertNotIn('start vectorwarp-api.service', calls)
        self.assertNotIn('start vectorwarp-processor.service', calls)
        self.assertNotIn('start vectorwarp-health-watchdog.timer', calls)
        self.assertFalse(self.state.exists())

    def test_pre_unpack_abort_restores_previously_active_watchdog_timer(self):
        pre = self.script('packaging/deb/preinst')
        result = self.call(pre, 'upgrade', '0.1.6', API_STATE='active',
                           WATCHDOG_TIMER_STATE='active', FAIL_STOP='vectorwarp-receiver.service')
        self.assertNotEqual(result.returncode, 0)
        calls = self.log.read_text().splitlines()
        self.assertIn('start vectorwarp-health-watchdog.timer', calls)
        self.assertLess(calls.index('--job-mode=ignore-dependencies start vectorwarp-api.service'),
                        calls.index('start vectorwarp-health-watchdog.timer'))

    def test_activate_only_snapshot_and_wait_for_api_before_processor(self):
        post = self.script('packaging/activate-upgrade')
        self.state.write_text('api=1\nprocessor=1\nsocket=1\nbroker=0\n')
        self.state.chmod(0o600)
        result = self.call(post)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(self.state.exists())
        calls = self.log.read_text().splitlines()
        self.assertLess(calls.index('--job-mode=ignore-dependencies start vectorwarp-api.service'),
                        next(i for i, line in enumerate(calls) if line.startswith('node ')))
        self.assertLess(next(i for i, line in enumerate(calls) if line.startswith('node ')),
                        calls.index('start vectorwarp-processor.service'))
        self.assertTrue(any(line.startswith('preserve-config=VECTORWARP_PRESERVE_CONFIG_BYTES_UNTIL_UPTIME=')
                            for line in calls), calls)
        self.assertFalse((self.base / 'preserve-config.env').exists())

    def test_failed_api_readiness_never_starts_processor_or_claims_activation(self):
        post = self.script('packaging/activate-upgrade')
        self.state.write_text('api=1\nprocessor=1\nsocket=1\nbroker=0\n')
        self.state.chmod(0o600)
        result = self.call(post, FAIL_NODE='1')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('activation failed', result.stderr)
        self.assertNotIn('start vectorwarp-processor.service', self.log.read_text())
        self.assertFalse(self.state.exists())
        self.assertFalse((self.base / 'preserve-config.env').exists())

    def test_failed_api_start_never_starts_processor_or_claims_activation(self):
        post = self.script('packaging/activate-upgrade')
        self.state.write_text('api=1\nprocessor=1\nsocket=1\nbroker=0\n')
        self.state.chmod(0o600)
        result = self.call(post, FAIL_START='vectorwarp-api.service')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('activation failed', result.stderr)
        self.assertNotIn('start vectorwarp-processor.service', self.log.read_text())
        self.assertFalse(self.state.exists())
        self.assertFalse((self.base / 'preserve-config.env').exists())

    def test_mixed_cohort_never_starts_any_service(self):
        post = self.script('packaging/activate-upgrade')
        self.state.write_text('api=1\nprocessor=1\nsocket=1\nbroker=1\n')
        self.state.chmod(0o600)
        result = self.call(post, FAIL_COHORT='78')
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.log.read_text().splitlines(), ['cohort-preflight'])

    def test_api_unit_scopes_and_cleans_the_upgrade_only_environment(self):
        unit = (ROOT / 'contrib/systemd/vectorwarp-api.service.in').read_text()
        self.assertIn('EnvironmentFile=-/run/vectorwarp-api-preserve-config.env', unit)
        self.assertNotIn('ExecStartPost=', unit)

    def test_activation_signal_traps_clean_then_terminate(self):
        script_text = (ROOT / 'packaging/activate-upgrade').read_text()
        for signal, status in (('HUP', 129), ('INT', 130), ('TERM', 143)):
            self.assertIn(f"trap 'cleanup; exit {status}' {signal}", script_text)

        script = self.script('packaging/activate-upgrade')
        self.state.write_text('api=1\nprocessor=1\nsocket=1\nbroker=0\n')
        self.state.chmod(0o600)
        process = subprocess.Popen(['sh', str(script)], env=self.env | {'NODE_DELAY': '.5'},
                                   text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            deadline = time.monotonic() + 3
            while time.monotonic() < deadline and process.poll() is None and (
                    not self.log.exists() or
                    '--job-mode=ignore-dependencies start vectorwarp-api.service' not in self.log.read_text()):
                time.sleep(.01)
            self.assertIsNone(process.poll(), 'activation exited before the API readiness boundary')
            self.assertIn('--job-mode=ignore-dependencies start vectorwarp-api.service', self.log.read_text())
            process.terminate()
            _, stderr = process.communicate(timeout=3)
            self.assertEqual(process.returncode, 143, stderr)
            self.assertNotIn('start vectorwarp-processor.service', self.log.read_text())
            self.assertFalse((self.base / 'preserve-config.env').exists())
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate(timeout=3)

    def test_first_install_never_quiesces(self):
        pre = self.script('packaging/deb/preinst')
        self.assertEqual(self.call(pre, 'install').returncode, 0)
        self.assertFalse(self.state.exists())
        self.assertFalse(self.log.exists())

    def test_first_install_refuses_an_unmanaged_source_footprint(self):
        pre = self.script('packaging/deb/preinst')
        self.package_prefix.mkdir()
        for argument in ('install', '1'):
            with self.subTest(argument=argument):
                result = self.call(pre, argument)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('not package-managed', result.stderr)
                self.assertFalse(self.log.exists())

    def test_manual_stop_stops_every_own_unit_and_removes_only_its_snapshot(self):
        result = self.call(self.script('packaging/deb/preinst'), 'manual-stop', SOCKET_STATE='active',
                           WATCHDOG_TIMER_STATE='active')
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = self.log.read_text().splitlines()
        self.assertIn('stop vectorwarp-health-watchdog.timer', calls)
        self.assertIn('stop vectorwarp-health-watchdog.service', calls)
        self.assertIn('stop vectorwarp-api.service', calls)
        self.assertLess(calls.index('stop vectorwarp-health-watchdog.timer'),
                        calls.index('stop vectorwarp-health-watchdog.service'))
        self.assertLess(calls.index('stop vectorwarp-health-watchdog.service'),
                        calls.index('stop vectorwarp-api.service'))
        self.assertIn('stop vectorwarp-receiver.service vectorwarp-receiver.socket vectorwarp-processor.service', calls)
        for unit in ('health-watchdog', 'api', 'receiver', 'processor', 'heimdall', 'restart'):
            self.assertIn(f'show --property=MainPID --value vectorwarp-{unit}.service', calls)
        self.assertIn('show --property=ActiveState --value vectorwarp-health-watchdog.timer', calls)
        self.assertIn('VectorWarp stopped: radar, web interface', result.stdout)
        self.assertFalse(self.state.exists())
        self.assertEqual(list(self.base.glob('manual-stop.*')), [])
        self.assertFalse(any('krakensdr' in call or 'sdrplay_apiService' in call for call in calls))

    def test_manual_stop_fails_if_watchdog_timer_remains_active(self):
        result = self.call(self.script('packaging/deb/preinst'), 'manual-stop',
                           WATCHDOG_TIMER_STATE='active', KEEP_WATCHDOG_TIMER_ACTIVE='1')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('vectorwarp-health-watchdog.timer remains active', result.stderr)
        self.assertNotIn('VectorWarp stopped:', result.stdout)

    def test_preinst_waits_for_transitioning_processor_to_settle(self):
        pre = self.script('packaging/deb/preinst')
        seq = self.base / 'processor.states'
        seq.write_text('activating\nactivating\nactive\n')
        result = self.call(pre, 'upgrade', '0.1.6', API_STATE='active', SOCKET_STATE='active',
                           PROCESSOR_STATES_FILE=str(seq), FAST_SLEEP='1')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.state.read_text(), 'api=1\nprocessor=1\nsocket=1\nbroker=0\n')
        self.state.unlink()
        self.log.unlink(missing_ok=True)
        seq.write_text('deactivating\ndeactivating\ninactive\n')
        result = self.call(pre, 'manual-stop', API_STATE='active', SOCKET_STATE='active',
                           PROCESSOR_STATES_FILE=str(seq), FAST_SLEEP='1')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('VectorWarp stopped:', result.stdout)

    def test_preinst_fails_bounded_when_processor_remains_in_transition(self):
        pre = self.script('packaging/deb/preinst')
        result = self.call(pre, 'upgrade', '0.1.6', API_STATE='active',
                           PROCESSOR_STATE='activating', FAST_SLEEP='1')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('cannot inspect processor state', result.stderr)
        self.assertIn('remained in transition', result.stderr)
        self.assertFalse(self.state.exists())
        calls = self.log.read_text().splitlines()
        self.assertGreaterEqual(calls.count('show --property=ActiveState --value vectorwarp-processor.service'), 41)
        self.assertFalse(any(line.startswith('stop ') for line in calls))

    def test_preinst_handles_legacy_not_found_watchdog_units_and_watchdog_stop_failures(self):
        pre = self.script('packaging/deb/preinst')
        # Legacy install without watchdog units must skip stop instead of aborting with exit 5.
        result = self.call(pre, 'upgrade', '0.1.6', API_STATE='active', SOCKET_STATE='active',
                           WATCHDOG_LOAD_STATE='not-found')
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = self.log.read_text().splitlines()
        self.assertNotIn('stop vectorwarp-health-watchdog.timer', calls)
        self.assertNotIn('stop vectorwarp-health-watchdog.service', calls)
        self.state.unlink()
        self.log.unlink(missing_ok=True)
        # Stopping a loaded watchdog service that fails must abort and restore previously active units.
        result = self.call(pre, 'upgrade', '0.1.6', API_STATE='active',
                           WATCHDOG_TIMER_STATE='active', FAIL_STOP='vectorwarp-health-watchdog.service')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('could not stop health watchdog', result.stderr)
        self.assertIn('start vectorwarp-health-watchdog.timer', self.log.read_text().splitlines())
        self.log.unlink(missing_ok=True)
        # manual-stop must fail if watchdog service remains active or keeps a MainPID.
        result = self.call(pre, 'manual-stop', WATCHDOG_STATE='active', KEEP_WATCHDOG_ACTIVE='1')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('vectorwarp-health-watchdog.service remains active', result.stderr)
        result = self.call(pre, 'manual-stop', NONZERO_PID_UNIT='vectorwarp-health-watchdog.service')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('vectorwarp-health-watchdog.service still has a running process', result.stderr)

    def test_preinst_transition_wait_fails_fast_when_restart_becomes_active(self):
        pre = self.script('packaging/deb/preinst')
        restart_file = self.base / 'restart.state'
        restart_file.write_text('inactive\n')
        sleep_cmd = self.tools / 'sleep'
        sleep_cmd.write_text(f'#!/bin/sh\necho active > "{restart_file}"\nexit 0\n')
        sleep_cmd.chmod(0o755)
        result = self.call(pre, 'upgrade', '0.1.6', API_STATE='active',
                           PROCESSOR_STATE='reloading', RESTART_STATE_FILE=str(restart_file))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('restart or local SDRplay build is active', result.stderr)
        self.assertFalse(self.state.exists())

    def test_manual_stop_preserves_pending_package_marker_without_service_actions(self):
        self.state.write_text('pending package activation\n')
        result = self.call(self.script('packaging/deb/preinst'), 'manual-stop')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('package update has not completed', result.stderr)
        self.assertEqual(self.state.read_text(), 'pending package activation\n')
        self.assertFalse(self.log.exists())
        self.assertEqual(list(self.base.glob('manual-stop.*')), [])

    def test_manual_stop_busy_refusal_changes_no_service(self):
        script = self.script('packaging/deb/preinst')
        for state in ({'BUILD_STATE': 'active'}, {'RESTART_STATE': 'active'}, {'JOB_STATE': '123'}):
            with self.subTest(state=state):
                self.log.unlink(missing_ok=True)
                result = self.call(script, 'manual-stop', **state)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(any(line.startswith(('stop ', 'start '))
                                     for line in self.log.read_text().splitlines()))
                self.assertFalse(self.state.exists())
                self.assertEqual(list(self.base.glob('manual-stop.*')), [])

    def test_manual_stop_rendered_custom_prefix_refuses_before_any_service_call(self):
        result = self.call(self.script('packaging/deb/preinst', prefix='/srv/vectorwarp'), 'manual-stop')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('custom installation prefix', result.stderr)
        self.assertFalse(self.log.exists())
        self.assertFalse(self.state.exists())

    def test_manual_stop_requires_systemd_and_zero_remaining_processes(self):
        script = self.script('packaging/deb/preinst')
        result = self.call(script, 'manual-stop', MAIN_PID='123')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('still has a running process', result.stderr)
        self.assertNotIn('VectorWarp stopped:', result.stdout)
        self.assertFalse(self.state.exists())
        self.assertEqual(list(self.base.glob('manual-stop.*')), [])
        self.systemd.rmdir()
        result = self.call(script, 'manual-stop')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('requires a running systemd', result.stderr)

    def test_upgrade_refuses_an_inflight_launcher_action_before_quiesce(self):
        pre = self.script('packaging/deb/preinst')
        lock = self.base / 'upgrade.lock'
        lock.touch(mode=0o600)
        with lock.open('r+') as held:
            fcntl.flock(held, fcntl.LOCK_SH | fcntl.LOCK_NB)
            result = self.call(pre, 'upgrade', '0.1.6', API_STATE='active')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('another VectorWarp service action', result.stderr)
        self.assertFalse(self.log.exists())
        self.assertFalse(self.state.exists())

    def test_lock_fifo_is_rejected_without_blocking(self):
        pre = self.script('packaging/deb/preinst')
        os.mkfifo(self.base / 'upgrade.lock', 0o600)
        result = self.call(pre, 'upgrade', '0.1.6')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('not a regular file', result.stderr)
        self.assertFalse(self.log.exists())

    def test_raced_busy_broker_is_not_killed_or_falsely_restored(self):
        pre = self.script('packaging/deb/preinst')
        # The installed-systemd test exercises the actual freezer. Here force
        # its failure after a queued broker activation to test shell unwind.
        pre.write_text(pre.read_text().replace('/usr/bin/python3 -I -', 'false'))
        result = self.call(pre, 'upgrade', '0.1.6', API_STATE='active',
                           SOCKET_STATE='active', BROKER_RACE='1')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('A receiver action may still be active', result.stderr)
        self.assertNotIn('start vectorwarp-receiver.socket', self.log.read_text())
        self.assertNotIn('start vectorwarp-api.service', self.log.read_text())
        self.assertNotIn('stop vectorwarp-receiver.service', self.log.read_text())

    def test_upgrade_restores_only_previously_active_api_and_helpers(self):
        post = self.script('packaging/activate-upgrade')
        # Retain web repair without reviving the old unconditional API enable:
        # stopped web/radar and boot policy are operator intent, not failures.
        for api in (0, 1):
            for socket, broker in ((0, 0), (1, 0), (0, 1), (1, 1)):
                with self.subTest(api=api, socket=socket, broker=broker):
                    self.log.unlink(missing_ok=True)
                    self.state.write_text(f'api={api}\nprocessor=0\nsocket={socket}\nbroker={broker}\n')
                    self.state.chmod(0o600)
                    result = self.call(post)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    calls = self.log.read_text().splitlines()
                    service_starts = [call for call in calls if
                                      call.startswith(('start ', 'enable ')) or
                                      call == '--job-mode=ignore-dependencies start vectorwarp-api.service']
                    expected = [f'start {unit}' for active, unit in (
                        (socket, 'vectorwarp-receiver.socket'),
                        (broker, 'vectorwarp-receiver.service')) if active]
                    if api:
                        expected.append('--job-mode=ignore-dependencies start vectorwarp-api.service')
                    self.assertEqual(service_starts, expected)
                    self.assertFalse(self.state.exists())
                    self.assertFalse((self.base / 'preserve-config.env').exists())

    def test_postinst_consumed_state_never_replays_activation(self):
        helper = self.tools / 'activate-upgrade'
        helper.write_text('#!/bin/sh\nprintf "activate-upgrade\\n" >>"$UPGRADE_TEST_LOG"\nexit 9\n')
        helper.chmod(0o755)
        result = self.call(self.postinst_upgrade_branch(), 'configure', '0.1.6')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('no pending upgrade state', result.stderr)
        self.assertEqual(self.log.read_text().splitlines(), ['daemon-reload'])

    def test_postinst_pending_state_calls_helper_once_and_propagates_failure(self):
        helper = self.tools / 'activate-upgrade'
        helper.write_text('#!/bin/sh\nprintf "activate-upgrade\\n" >>"$UPGRADE_TEST_LOG"\n'
                          'rm "$UPGRADE_TEST_STATE"\nexit 9\n')
        helper.chmod(0o755)
        self.state.write_text('api=1\nprocessor=0\nsocket=1\nbroker=0\n')
        self.env['UPGRADE_TEST_STATE'] = str(self.state)
        script = self.postinst_upgrade_branch()
        result = self.call(script, 'configure', '0.1.6')
        self.assertEqual(result.returncode, 9, result.stderr)
        self.assertEqual(self.log.read_text().splitlines(), ['daemon-reload', 'activate-upgrade'])
        self.assertFalse(self.state.exists())
        result = self.call(script, 'configure', '0.1.6')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('no pending upgrade state', result.stderr)
        self.assertEqual(self.log.read_text().splitlines(),
                         ['daemon-reload', 'activate-upgrade', 'daemon-reload'])


if __name__ == '__main__':
    unittest.main()
