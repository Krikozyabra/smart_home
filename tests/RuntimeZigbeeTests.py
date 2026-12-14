"""Exercise the console and a simulated Zigbee2MQTT bridge on loopback."""
import json
import os
from pathlib import Path
import select
import socket
import sqlite3
import subprocess
import sys
import time
import unittest

from RuntimeTests import App, RuntimeCase, environment

BROKER, PUB, SUB = sys.argv[2:5]
BASE = 'private-test/bridge-one'
FIXTURE = Path(__file__).parent / 'drivers/zigbee2mqtt/bridge-devices.json'


def receive(pipe, expected):
    deadline = time.monotonic() + 8
    pending = b''
    while time.monotonic() < deadline:
        if not select.select([pipe], [], [], max(0, deadline - time.monotonic()))[0]:
            break
        data = os.read(pipe.fileno(), 65536)
        if not data:
            break
        pending += data
        if expected.encode() in pending:
            return
    raise AssertionError(f'Missing {expected!r} in {pending[-500:]!r}')


def stop(child):
    if child.poll() is None:
        child.terminate()
        child.wait(timeout=5)
    child.stdout.close()


class Bridge(RuntimeCase):
    def setUp(self):
        super().setUp()
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            self.port = sock.getsockname()[1]
        self.args = ['-h', '127.0.0.1', '-p', str(self.port), '-q', '1']
        self.env = dict(environment(), XDG_CONFIG_HOME=self.disk.name)
        self.log = Path(self.disk.name) / 'runtime.log'
        self.flags = ['--zigbee-enabled=1', '--mqtt-host=127.0.0.1',
                      '--mqtt-port', str(self.port), '--zigbee-base-topic', BASE,
                      '--log-level=debug', '--log-file', str(self.log)]
        self.catalog = json.loads(FIXTURE.read_text())

    def broker(self, anonymous=True):
        config = Path(self.disk.name) / 'broker.conf'
        config.write_text(f'listener {self.port} 127.0.0.1\npersistence false\n'
                          f'allow_anonymous {"true" if anonymous else "false"}\n')
        broker = subprocess.Popen([BROKER, '-c', str(config)], stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, env=self.env)
        self.addCleanup(stop, broker)
        receive(broker.stdout, ' running')
        return broker

    def publish(self, topic, payload, retain=False):
        subprocess.run([PUB, *self.args, '-t', f'{BASE}/{topic}', '-s',
                        *(['-r'] if retain else [])], check=True, env=self.env,
                       input=json.dumps(payload, separators=(',', ':')).encode(), timeout=5)

    def observe(self):
        self.publish('probe', {'ready': True}, True)
        observer = subprocess.Popen([SUB, *self.args, '-t', f'{BASE}/#', '-v'],
                                    env=self.env, stdout=subprocess.PIPE)
        self.addCleanup(stop, observer)
        receive(observer.stdout, 'probe {"ready":true}')
        return observer.stdout

    def records(self):
        with sqlite3.connect(self.active_path() / 'state.sqlite') as db:
            return dict(db.execute("select physical_id,local_id from devices where driver_id='zigbee'"))

    def test_console_and_recovery(self):
        # A second, known field on the presence sensor must survive malformed data.
        self.catalog[3]['definition']['exposes'].append(
            {'type': 'numeric', 'name': 'battery', 'property': 'battery', 'access': 1, 'unit': '%'})
        app = App(self, ready=False, extra=self.flags)
        app.expect('Scan: 3 processed, 1 errors')
        app.initial_save()
        app.expect('broker unavailable, retry scheduled', stderr=True)
        app.send('device 1 brightness.get\n')
        app.expect('Device 1 brightness.get: 50')
        broker = self.broker()
        observer = self.observe()
        self.publish('hall/relay', {'state_l1': 'ON'}, True)
        self.publish('bridge/devices', self.catalog, True)
        self.publish('bridge/state', {'state': 'online'}, True)
        app.expect('Zigbee: ready, 7 routes')
        app.expect('Saved revision 4')
        ids = self.records()
        self.assertEqual(len(ids), 7)
        lamp = ids[self.catalog[0]['ieee_address']]
        first, second = [ids[self.catalog[1]['ieee_address'] + '/ep/l' + n] for n in '12']
        sensor = ids[self.catalog[3]['ieee_address']]
        for _ in range(2):
            app.send('scan\nlist\n')
            app.expect('Scan: 10 processed, 0 errors')
            app.expect(f'Device {lamp} living_room/lamp light room=living_room')
        app.send(f'device {lamp} brightness.set 75\n')
        app.expect('brightness.set: accepted for MQTT publication')
        receive(observer, 'living_room/lamp/set {"brightness":191}')
        app.send(f'device {lamp} brightness.get\n')
        app.expect(f'Device {lamp} brightness.get: 50')
        self.publish('living_room/lamp', {'brightness': 191})
        app.expect('Saved revision 5')
        self.publish('living_room/lamp', {'brightness': 191})
        app.send(f'device {lamp} brightness.get\ndevice {second} on_off.set true\n')
        app.expect(f'Device {lamp} brightness.get: 75')
        app.expect(f'Device {second} on_off.set: accepted for MQTT publication')
        receive(observer, 'hall/relay/set {"state_l2":"ON"}')
        self.publish('hall/relay', {'state_l2': 'ON'})
        app.expect('Saved revision 6')
        self.publish('hall/relay', {'state_l1': 'OFF'})
        app.expect('Saved revision 7')
        app.send(f'device {first} on_off.get\ndevice {second} on_off.get\n')
        app.expect(f'Device {first} on_off.get: false')
        app.expect(f'Device {second} on_off.get: true')
        for revision, value in enumerate([True, False], 8):
            self.publish('hall/presence', {'occupancy': value, 'battery': 82 if value else 'bad'})
            app.expect(f'Saved revision {revision}')
            app.send(f'device {sensor} presence.get\ndevice {sensor} battery.get\n')
            app.expect(f'Device {sensor} presence.get: {str(value).lower()}')
            app.expect(f'Device {sensor} battery.get: 82')
        self.publish('bridge/state', {'state': 'offline'}, True)
        app.expect('Zigbee: bridge offline', stderr=True)
        app.send(f'device {lamp} brightness.set 25\ndevice {lamp} brightness.get\n')
        app.expect(f'Device {lamp} error:', stderr=True)
        app.expect(f'Device {lamp} brightness.get: 75')
        self.publish('bridge/state', {'state': 'online'}, True)
        self.publish('bridge/devices', self.catalog, True)
        app.expect('Zigbee: ready, 7 routes')
        app.finish()
        self.assertEqual(ids, self.records())
        log = self.log.read_text()
        self.assertEqual(log.count('Zigbee: bridge offline.'), 1)
        for value in (BASE, '127.0.0.1', 'living_room/lamp', '0x0000000000000001', 'state_l2'):
            self.assertNotIn(value, log)

        self.catalog[0]['friendly_name'] = 'renamed/lamp'
        self.publish('bridge/devices', self.catalog, True)
        offline = App(self)
        offline.send(f'show {lamp}\ndevice {lamp} brightness.set 42\n')
        offline.expect(f'Device {lamp} living_room/lamp light room=living_room')
        offline.expect('brightness = 75')
        offline.expect(f'Device {lamp} error:', stderr=True)
        offline.finish()
        again = App(self, ready=False, extra=self.flags)
        again.expect('Zigbee: ready, 7 routes')
        again.send(f'device {lamp} brightness.set 25\n')
        again.expect('brightness.set: accepted for MQTT publication')
        receive(observer, 'renamed/lamp/set {"brightness":64}')
        stop(broker)
        again.expect('Zigbee: MQTT connection lost', stderr=True)
        again.send(f'device {lamp} brightness.set 42\ndevice {lamp} brightness.get\n')
        again.expect(f'Device {lamp} error:', stderr=True)
        again.expect(f'Device {lamp} brightness.get: 75')
        self.broker()
        self.publish('bridge/state', {'state': 'online'}, True)
        self.publish('bridge/devices', self.catalog, True)
        again.expect('Zigbee: ready, 7 routes')
        again.finish()
        self.assertEqual(ids, self.records())

    def test_no_retry_after_rejected_connack(self):
        self.broker(anonymous=False)
        app = App(self, ready=False, extra=self.flags)
        app.expect('retries stopped', stderr=True)
        app.send('device 1 brightness.get\n')
        app.expect('Device 1 brightness.get: 50')
        app.finish()
        self.assertEqual(self.log.read_text().count('retries stopped'), 1)

    def test_invalid_tls_chain_stops_retries(self):
        self.broker()
        ca = Path(self.disk.name) / 'invalid-ca.pem'
        ca.write_text('not a CA certificate')
        app = App(self, ready=False, extra=[*self.flags, '--mqtt-ca-file', str(ca)])
        app.expect('TLS failure, retries stopped', stderr=True)
        app.send('device 1 brightness.get\n')
        app.expect('Device 1 brightness.get: 50')
        app.finish()
        self.assertNotIn('retry scheduled', self.log.read_text())

    def test_console_during_telemetry_and_legacy_binding(self):
        self.broker()
        self.publish('bridge/state', {'state': 'online'}, True)
        self.publish('bridge/devices', self.catalog, True)
        legacy = 'former/lamp'
        address = self.catalog[0]['ieee_address']
        flags = [*self.flags, '--zigbee-messages-per-tick=2', '--zigbee-binding',
                 f'{legacy}={address}']
        app = App(self, ready=False, extra=flags)
        app.expect('Zigbee: ready, 7 routes')
        app.expect('Saved revision 3')
        lamp = self.records()[legacy]
        with subprocess.Popen([PUB, *self.args, '-t', f'{BASE}/living_room/lamp', '-l'],
                              env=self.env, stdin=subprocess.PIPE) as stream:
            stream.stdin.write(b'{"brightness":191}\n' * 96)
            stream.stdin.flush()
            app.expect('Saved revision 4')
            app.send(f'device {lamp} brightness.get\n')
            app.expect(f'Device {lamp} brightness.get: 75')
            stream.stdin.write(b'{"brightness":127}\n')
            stream.stdin.close()
            self.assertEqual(stream.wait(timeout=5), 0)
        app.expect('Saved revision 5')
        app.finish()
        missing = self.cli(*self.flags)
        self.assertEqual(missing.returncode, 2)
        self.assertIn('Missing Zigbee inventory binding', missing.stderr)
        restored = App(self)
        restored.send(f'device {lamp} brightness.get\n')
        restored.expect(f'Device {lamp} brightness.get: 50')
        restored.finish()


if __name__ == '__main__':
    unittest.main(argv=[sys.argv[0]], verbosity=2)
