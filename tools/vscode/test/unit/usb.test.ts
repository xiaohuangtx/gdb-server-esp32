import * as assert from 'assert';
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import { spawnSync } from 'child_process';
import { test } from 'node:test';
import { programFlash } from '../../src/core/flash';
import { elfHasSymbol, parseIntelHex } from '../../src/core/image';
import {
    OpenOcdCommand, OpenOcdError, adapterCommands, afterTargetCommands, diagnose, findProbe, getVersion, parseProbeInfo, parseVersion, runCommands, serverPorts, startGdbServer,
    targetForFlashDriver, versionOk,
} from '../../src/core/openocd';
import { RspClient } from '../../src/core/rsp';
import { ROOT, python } from './helpers';

const FIXTURES = path.join(ROOT, '..', 'skill', 'tests', 'fixtures');
const fake: OpenOcdCommand = { path: python(), prefixArgs: [path.join(ROOT, 'test', 'fake_openocd.py')] };
const options = { target: 'target/stm32f4x.cfg', speed: 2000, vidpid: '303a:4010' };

function withLog<T>(run: (read: () => any[]) => Promise<T>): Promise<T> {
    const file = path.join(os.tmpdir(), `fake-openocd-${process.pid}-${Date.now()}.jsonl`);
    process.env.FAKE_OPENOCD_LOG = file;
    const read = () => (fs.existsSync(file) ? fs.readFileSync(file, 'utf8').trim().split('\n').filter(Boolean).map(l => JSON.parse(l)) : []);
    return run(read).finally(() => {
        delete process.env.FAKE_OPENOCD_LOG;
        fs.rmSync(file, { force: true });
    });
}

test('OpenOCD adapter commands: CMSIS-DAP over USB bulk, this probe, SWD', () => {
    assert.deepStrictEqual(adapterCommands({ ...options, serial: 'ABC123', cputapid: '0x2ba01477' }), [
        'source [find interface/cmsis-dap.cfg]',
        'catch {cmsis-dap backend usb_bulk}',
        'if {[catch {adapter usb vid_pid 0x303a 0x4010}]} {if {[catch {cmsis-dap vid_pid 0x303a 0x4010}]} {cmsis_dap_vid_pid 0x303a 0x4010}}',
        'adapter serial ABC123',
        'transport select swd',
        'adapter speed 2000',
        'set CPUTAPID 0x2ba01477',
    ]);
    assert.ok(!adapterCommands({ target: 'x', speed: 1000 }).some(c => c.includes('vid_pid')), 'no VID:PID: any probe');
    assert.strictEqual(adapterCommands({ target: 'x', speed: 1000, serial: 'a b{c}' })[2], 'adapter serial {a bc}');
    // The 0.12.0 release has only gdb_port; newer ones "gdb port"
    assert.deepStrictEqual(serverPorts('3333'), ['-c', 'if {[catch {gdb port 3333}]} {gdb_port 3333}',
        '-c', 'if {[catch {tcl port disabled}]} {tcl_port disabled}', '-c', 'if {[catch {telnet port disabled}]} {telnet_port disabled}']);
});

test('OpenOCD versions, failures, targets by chip, ELF symbols', () => {
    assert.strictEqual(parseVersion('Open On-Chip Debugger 0.12.0+dev-01850 (2024-12-07)'), '0.12.0');
    assert.strictEqual(parseVersion('xPack Open On-Chip Debugger 0.11.0'), '0.11.0');
    assert.strictEqual(parseVersion('nothing'), undefined);
    assert.ok(versionOk('0.12.0') && versionOk('1.0.0') && !versionOk('0.11.0'));
    assert.strictEqual(diagnose('Info : x\nError: unable to find a matching CMSIS-DAP device\n').code, 'no-probe');
    assert.strictEqual(diagnose('Error: unable to find a matching CMSIS-DAP device\n').line, 'Error: unable to find a matching CMSIS-DAP device');
    assert.strictEqual(diagnose('Warn : UNEXPECTED idcode: 0x2ba01477\nError: expected 1 of 1').code, 'no-target');
    assert.strictEqual(diagnose('Error: libusb_claim_interface() failed with LIBUSB_ERROR_BUSY').code, 'busy');
    assert.strictEqual(diagnose("Error: Can't find target/stm32xx.cfg").code, 'no-config');
    assert.strictEqual(targetForFlashDriver('STM32F4'), 'target/stm32f4x.cfg');
    assert.strictEqual(targetForFlashDriver('STM32G0 (FLM)'), 'target/stm32g0x.cfg');
    assert.strictEqual(targetForFlashDriver('GD32F1'), undefined);
    const elf = fs.readFileSync(path.join(FIXTURES, 'd2_O0.elf'));
    assert.ok(elfHasSymbol(elf, 'compute'));
    assert.ok(!elfHasSymbol(elf, 'comp'), 'whole names only');
    assert.ok(!elfHasSymbol(elf, '_SEGGER_RTT'));
});

test('USB flash: OpenOCD as GDB server, then programFlash over it (fake OpenOCD)', () => withLog(async read => {
    assert.strictEqual(await getVersion(fake), '0.12.0');
    const segments = parseIntelHex(fs.readFileSync(path.join(FIXTURES, 'expected', 'd2_O0.hex'), 'latin1'));
    const server = await startGdbServer(fake, options);
    try {
        const rsp = await RspClient.connect('127.0.0.1', server.port);
        try {
            const result = await programFlash(rsp, segments, { reset: true });
            assert.ok(result.bytes > 0);
        } finally {
            await rsp.monitor('shutdown', 3000).catch(() => undefined);
            rsp.destroy();
        }
    } finally {
        await server.stop();
    }
    const entries = read();
    const args: string[] = entries[0].args;
    assert.ok(args.includes('source [find interface/cmsis-dap.cfg]'));
    assert.strictEqual(args[args.indexOf('-f') + 1], 'target/stm32f4x.cfg');
    assert.ok(args.includes('bindto 127.0.0.1'));
    const packets = entries.filter(e => e.packet).map(e => e.packet);
    for (const want of ['vFlashDone', 'qRcmd,72657365742068616c74']) {  // "reset halt"
        assert.ok(packets.includes(want), want);
    }
    assert.ok(packets.some((p: string) => p.startsWith('qCRC:')));
}));

test('USB: OpenOCD failing to start is reported with its error; one-shot commands', () => withLog(async read => {
    process.env.FAKE_OPENOCD_FAIL = 'no-probe';
    try {
        await assert.rejects(startGdbServer(fake, options), (e: unknown) =>
            e instanceof OpenOcdError && diagnose(e.output).code === 'no-probe' && /CMSIS-DAP device/.test(e.message));
        // Not there at all (removed after it was checked): an error at once, not a wait forever
        await assert.rejects(startGdbServer({ path: '/nonexistent/openocd' }, options, { timeoutMs: 60000 }), (e: unknown) =>
            e instanceof OpenOcdError && /cannot run/.test(e.message));
    } finally {
        delete process.env.FAKE_OPENOCD_FAIL;
    }
    const output = await runCommands(fake, options, ['reset run']);
    assert.match(output, /reset run/);
    const args: string[] = read().pop().args;
    assert.deepStrictEqual(args.slice(-6), ['-c', 'init', '-c', 'reset run', '-c', 'shutdown']);
}));

test('USB: looking for the probe only opens it, no target config', () => withLog(async read => {
    assert.deepStrictEqual(parseProbeInfo('Info : CMSIS-DAP: Serial# = 3C8427C3A9F0\nInfo : CMSIS-DAP: FW Version = 2.1.0\n'),
        { found: true, serial: '3C8427C3A9F0', firmware: '2.1.0' });
    assert.strictEqual(parseProbeInfo('Error: unable to find a matching CMSIS-DAP device\n').found, false);
    const { target: _target, ...probe } = options;
    assert.deepStrictEqual(await findProbe(fake, probe), { serial: '3C8427C3A9F0', firmware: '2.1.0' });
    const args: string[] = read().pop().args;
    assert.ok(!args.includes('-f'), 'no target config');
    assert.deepStrictEqual(args.slice(-4), ['-c', 'init', '-c', 'shutdown']);
    process.env.FAKE_OPENOCD_FAIL = 'no-probe';
    try {
        await assert.rejects(findProbe(fake, probe), (e: unknown) => e instanceof OpenOcdError && diagnose(e.output).code === 'no-probe');
    } finally {
        delete process.env.FAKE_OPENOCD_FAIL;
    }
}));

// The real OpenOCD, when installed: the commands must parse; without the probe it stops at finding it
const realOpenOcd = spawnSync('openocd', ['--version'], { encoding: 'utf8' });
test('real OpenOCD takes the adapter commands (no probe plugged in)', { skip: realOpenOcd.status !== 0 && !realOpenOcd.stderr ? 'no openocd' : false }, async () => {
    const command = { path: 'openocd' };
    const version = await getVersion(command);
    assert.ok(version && versionOk(version), `version ${version}`);
    await assert.rejects(startGdbServer(command, { ...options, vidpid: 'ffff:fffe' }, { timeoutMs: 20000 }), (e: unknown) => {
        assert.ok(e instanceof OpenOcdError);
        // Getting as far as looking for the probe: every command before it was taken
        // (a command OpenOCD does not know ends it before, as "gdb port" did on 0.12.0)
        assert.strictEqual(diagnose(e.output).code, 'no-probe', e.output);
        return true;
    });
    await assert.rejects(findProbe(command, { speed: 1000, vidpid: 'ffff:fffe' }), (e: unknown) =>
        e instanceof OpenOcdError && diagnose(e.output).code === 'no-probe');
});

test('real OpenOCD: the clock the user chose wins over the target config\'s, in reset-init too', { skip: realOpenOcd.status !== 0 && !realOpenOcd.stderr ? 'no openocd' : false }, async () => {
    // A dummy adapter: the configs load without a probe; what the clock is after them
    const speedAfter = (target: string, speedSet: boolean, event = false) => {
        const o = { target, speed: 200, speedSet };
        const args = ['-c', 'adapter driver dummy', '-c', 'adapter speed 200', '-f', target];
        for (const c of afterTargetCommands(o)) {
            args.push('-c', c);
        }
        args.push('-c', event ? 'echo "event=[[target current] cget -event reset-init]"' : 'echo "speed=[adapter speed]"', '-c', 'shutdown');
        return spawnSync('openocd', args, { encoding: 'utf8' }).stderr;
    };
    assert.match(speedAfter('target/stm32f1x.cfg', true), /speed=adapter speed: 200 kHz/);
    assert.match(speedAfter('target/stm32f1x.cfg', false), /speed=adapter speed: 1000 kHz/, 'not chosen: the config\'s');
    // stm32f4x raises it to 8000 kHz in reset-init (before flashing): ours comes after, its PLL setup stays
    const event = speedAfter('target/stm32f4x.cfg', true, true);
    assert.match(event, /adapter speed 8000[\s\S]*adapter speed 200\s*$/m);
    assert.match(event, /RCC_PLLCFGR/);
    assert.deepStrictEqual(afterTargetCommands({ target: 'x', speed: 4000 }), [], 'the default: nothing after the config');
});
