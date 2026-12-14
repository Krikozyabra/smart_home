"""Opt-in SNZB-06P check on the Pi. Uses a private runtime store and the live broker."""
import argparse
import json
from pathlib import Path
import re
import statistics
import subprocess
import time


def mqtt(program, *args):
    result = subprocess.run([program, '-h', '127.0.0.1', '-q', '1', '-W', '4', *args],
                            capture_output=True, timeout=6)
    if result.returncode:
        raise RuntimeError(f'{program} failed to receive a message')
    return json.loads(result.stdout)


def sensor_topic():
    catalog = mqtt('mosquitto_sub', '-t', 'zigbee2mqtt/bridge/devices', '-C', '1')
    sensors = [d for d in catalog if d.get('model_id') == 'SNZB-06P'
               and d.get('interview_state') == 'SUCCESSFUL' and d.get('supported')
               and not d.get('disabled')]
    if len(sensors) != 1:
        raise RuntimeError('Expected exactly one paired SNZB-06P')
    sensor = sensors[0]
    fields = sensor['definition']['exposes']
    if not any(f.get('property') == 'occupancy' and f['access'] & 5 == 5 for f in fields):
        raise RuntimeError('Sensor does not support occupancy reports and GET')
    name = sensor['friendly_name']
    if (name.split('/')[0] == 'bridge' or '+' in name or '#' in name or
            any(part in ('', 'get', 'set', 'availability') for part in name.split('/'))):
        raise RuntimeError('Unexpected sensor topic')
    return 'zigbee2mqtt/' + name


def read_presence(app, device):
    app.send(f'device {device} presence.get\n')
    return app.expect(rf'Device {device} presence\.get: (true|false)')[1] == 'true'


def run(count):
    # The existing process harness takes the executable from sys.argv[1].
    from RuntimeTests import App, RuntimeCase

    topic = sensor_topic()
    case = RuntimeCase()
    case.setUp()
    try:
        app = App(case, ready=False, extra=['--zigbee-enabled=1', '--mqtt-host=127.0.0.1'])
        app.expect(r'Zigbee: ready, [1-9]\d* routes')
        identity = None
        for _ in range(2):
            app.send('scan\nlist\n')
            app.expect(r'Scan: \d+ processed, 0 errors')
            name = re.escape(topic.split('/', 1)[1])
            current = app.expect(rf'Device (\d+) {name} device room=(\S+)').groups()
            if identity and current != identity:
                raise AssertionError('Sensor identity or room changed after scan')
            identity = current
        device, room = identity
        print(f'SNZB-06P id={device} room={room}', flush=True)
        latencies = []
        values = set()
        for index in range(count):
            if index:
                time.sleep(5)
            start = time.monotonic()
            report = mqtt('mosquitto_rr', '-V', 'mqttv311', '-R', '-t', topic + '/get',
                          '-e', topic, '-m', '{"occupancy":""}')
            latencies.append((time.monotonic() - start) * 1000)
            expected = report['occupancy']
            if not isinstance(expected, bool):
                raise AssertionError('Invalid occupancy value')
            # A repeated value can already match in RAM before the next 25 ms MQTT tick.
            # Give the reactor two ticks, then verify the reading and the shutdown counters.
            time.sleep(0.05)
            deadline = time.monotonic() + 3
            while read_presence(app, device) != expected:
                if time.monotonic() >= deadline:
                    raise AssertionError('Local presence differs from the report')
                time.sleep(0.025)
            values.add(expected)
        status = Path(f'/proc/{app.process.pid}/status').read_text()
        peak = re.search(r'VmHWM:\s+(\d+)', status)[1]
        app.finish()
        if 'incoming messages lost' in app.errors or 'unapplied messages' in app.errors:
            raise AssertionError('Runtime reported missing or unapplied messages')
        offline = App(case)
        if read_presence(offline, device) != expected:
            raise AssertionError('The last reading was not restored offline')
        offline.finish()
        print(f'reports={count} values={sorted(values)} peak_RSS_KiB={peak} '
              f'median_request_to_report_ms={statistics.median(latencies):.1f} '
              f'saves_including_start_and_exit={app.output.count("Saved revision ")}')
    finally:
        case.doCleanups()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable')
    parser.add_argument('count', type=int, nargs='?', default=3)
    options = parser.parse_args()
    if options.count < 1:
        parser.error('count must be positive')
    run(options.count)
