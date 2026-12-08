"""Exercise the actual embedded LaunchAgent with a model of the JXA bridge."""

import ast
import pathlib
import plistlib
import shlex
import shutil
import subprocess
import unittest


class BluetoothLoginAgent(unittest.TestCase):
    def test_login_reconnect(self):
        source = (pathlib.Path(__file__).resolve().parents[1] /
                  "package/BootWatchdogPolicy.c").read_text()
        literal = source.split("static const char bt_power_agent_plist[] =", 1)[1]
        xml = ast.literal_eval("(" + literal.split(";\n\n", 1)[0] + ")")
        job = plistlib.loads(xml.encode())
        self.assertTrue(job["RunAtLoad"])
        shell, flag, script = job["ProgramArguments"]
        self.assertEqual((shell, flag), ("/bin/sh", "-c"))
        if sh := shutil.which("sh"):
            subprocess.run([sh, "-n", "-c", script], check=True)
            mock = script.replace("/dev/cu.BLTH", "/dev/null").replace("/usr/bin/osascript", "echo")
            for uid in (0, 501):
                cmd = mock.replace("/usr/bin/id -u", f"echo {uid}")
                output = subprocess.check_output([sh, "-c", cmd], text=True)
                self.assertIn("IOBluetoothPreferenceSetControllerPowerState(1)", output)
                self.assertEqual("pairedDevices" in output, uid != 0)
        args = shlex.split(script.split("exec /usr/bin/osascript ", 1)[1])
        self.assertEqual(args[:-1], ["-l", "JavaScript", "-e"])
        node = shutil.which("node") or shutil.which("node.exe")
        self.assertIsNotNone(node, "Node.js is required for the JXA model")
        subprocess.run([node, "-e", MODEL], input=args[-1], text=True, check=True)


MODEL = r"""
const assert = require('node:assert/strict');
const script = new (require('node:vm').Script)(require('node:fs').readFileSync(0, 'utf8'));
function run(frames, expectedCalls, expectedWaits) {
    const calls = [];
    const waits = [];
    let pass = -1;
    const $ = () => null;
    $.IOBluetoothHostController = {get defaultController() {
        return {powerState: frames[pass] === 'off' ? 0 : 1};
    }};
    $.IOBluetoothDevice = {get pairedDevices() {
        const list = frames[pass];
        assert.notEqual(list, 'off');
        return list && {count: list.length, objectAtIndex: i => list[i]};
    }};
    function device(addressString, classOfDevice, overrides = {}) {
        return {addressString, classOfDevice, isPaired: true, isConnected: false,
            openConnectionWithPageTimeoutAuthenticationRequired(target, timeout, auth) {
                assert.equal(target, null);
                assert.equal(auth, true);
                assert.ok(timeout === 0x2000 || timeout === 0x1000);
                calls.push([pass, addressString]);
                if (this.connectOnOpen) this.isConnected = true;
                return this.error || 0;
            }, ...overrides};
    }
    frames = frames.map(f => Array.isArray(f) ? f.map(d => device(...d)) : f);
    try {
        script.runInNewContext({$, ObjC: {import() {}, unwrap: x => x},
            delay(seconds) {
                waits.push(seconds);
                if (++pass >= frames.length) throw new Error('STOP');
            }}, {timeout: 1000});
    } catch (e) {
        if (e.message !== 'STOP') throw e;
    }
    assert.deepEqual(calls, expectedCalls);
    if (expectedWaits) assert.deepEqual(waits, expectedWaits);
}
const kb = ['keyboard', 0x2540], mouse = ['mouse', 0x0580], combo = ['combo', 0x05c0];
const kbConn = [...kb, {isConnected: true}], failed = [...kb, {error: 1}], removed = [...kb, {isPaired: false}];
run(['off', null, [kb]], [[2, 'keyboard']], [2, 5, 10, 6]);
run([[], [mouse, combo], [mouse, combo]], [[1, 'mouse'], [1, 'combo'], [2, 'mouse'], [2, 'combo']]);
run([[kbConn], [kbConn], [kbConn], [kb], [kbConn]], [[3, 'keyboard']], [2, 5, 10, 12, 6, 12]);
run([[failed], 'off', [kb]], [[0, 'keyboard'], [2, 'keyboard']], [2, 5, 10, 6]);
run([[removed, ['audio', 0x0440], ['gamepad', 0x0508], ['unknown', 0]], [], []], [], [2, 5, 10, 12]);
"""


if __name__ == "__main__":
    unittest.main()
