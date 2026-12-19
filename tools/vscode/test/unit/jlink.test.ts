import * as assert from 'assert';
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import { test } from 'node:test';
import { FlashError, checkReadable, programFlash } from '../../src/core/flash';
import { parseIntelHex, toIntelHex } from '../../src/core/image';
import {
    JLINK_RESET, JLinkError, JLinkTools, commanderArgs, resetCommands, defaultDirs, diagnose, exportDeviceList, flashCommands, gdbServerArgs,
    getVersion, listProbes, parseDeviceList, parseEmuList, parseVersion, runCommander, startGdbServer, suggestPrefix, versionOk,
} from '../../src/core/jlink';
import { RspClient } from '../../src/core/rsp';
import { ROOT, python } from './helpers';

const FIXTURES = path.join(ROOT, '..', 'skill', 'tests', 'fixtures');
const script = path.join(ROOT, 'test', 'fake_jlink.py');
const fake: JLinkTools = { gdbServer: python(), commander: python(), gdbServerPrefix: [script, 'gdbserver'], commanderPrefix: [script, 'commander'] };
const options = { device: 'STM32F407VG', speed: 2000 };

function withEnv<T>(env: Record<string, string>, run: (read: () => any[]) => Promise<T>): Promise<T> {
    const file = path.join(os.tmpdir(), `fake-jlink-${process.pid}-${Date.now()}.jsonl`);
    const all = { FAKE_JLINK_LOG: file, ...env };
    Object.assign(process.env, all);
    const read = () => (fs.existsSync(file) ? fs.readFileSync(file, 'utf8').trim().split('\n').filter(Boolean).map(l => JSON.parse(l)) : []);
    return run(read).finally(() => {
        for (const key of Object.keys(process.env).filter(k => k.startsWith('FAKE_JLINK_'))) {
            delete process.env[key];
        }
        fs.rmSync(file, { force: true });
    });
}

const segments = () => parseIntelHex(fs.readFileSync(path.join(FIXTURES, 'expected', 'd2_O0.hex'), 'latin1'));

test('J-Link: GDB server and Commander arguments', () => {
    assert.deepStrictEqual(gdbServerArgs({ ...options, serial: '678839261' }, { gdb: 1, swo: 2, telnet: 3, rtt: 4 }), [
        '-nogui', '-singlerun', '-noir', '-nohalt', '-LocalhostOnly', '1', '-if', 'SWD', '-device', 'STM32F407VG', '-speed', '2000',
        '-port', '1', '-swoport', '2', '-telnetport', '3', '-RTTTelnetPort', '4', '-select', 'USB=678839261']);
    assert.deepStrictEqual(commanderArgs(options), ['-NoGui', '1', '-ExitOnError', '1', '-AutoConnect', '1', '-If', 'SWD',
        '-Device', 'STM32F407VG', '-Speed', '2000']);
    assert.deepStrictEqual(commanderArgs({ ...options, serial: '12' }).slice(-2), ['-USB', '12']);
    assert.deepStrictEqual(flashCommands('C:\\t\\image.hex', [{ file: 'C:\\t\\segment0.bin', addr: 0x08000000 }]),
        ['r', 'h', 'loadfile "C:/t/image.hex"', 'verifybin "C:/t/segment0.bin", 0x08000000', 'r', 'g']);
    assert.deepStrictEqual(JLINK_RESET, { resetHalt: ['reset', 'halt'], resetRun: ['reset', 'go'] });
    // Halted stays halted after Commander exits (checked on an STM32F401CC: without it the core runs again)
    assert.deepStrictEqual(resetCommands(true), ['exec SetRestartOnClose = 0', 'r', 'h']);
    assert.deepStrictEqual(resetCommands(false), ['r', 'g']);
    assert.deepStrictEqual(defaultDirs('win32', { ProgramFiles: 'C:\\PF', 'ProgramFiles(x86)': 'C:\\PF86' }),
        [path.join('C:\\PF', 'SEGGER', 'JLink'), path.join('C:\\PF86', 'SEGGER', 'JLink')]);
});

test('J-Link: versions, failures (the real tools\' messages), device list', () => {
    assert.strictEqual(parseVersion('SEGGER J-Link Commander V9.64 (Compiled Jul 29 2026 13:59:04)'), '9.64');
    assert.strictEqual(parseVersion('SEGGER J-Link GDB Server V7.94e Command Line Version'), '7.94e');
    assert.strictEqual(parseVersion('nothing'), undefined);
    assert.ok(versionOk('9.64') && versionOk('7.00') && !versionOk('6.98'));
    // Messages as V9.64 prints them
    assert.strictEqual(diagnose("J-Link is connected.\nFailed to get index for device name 'FOOBAR123'.GDBServer will be closed...\nShutting down...\nCould not connect to target.").code, 'unknown-device');
    assert.strictEqual(diagnose('The selected device "FOOBAR123" is unknown to this software version.\nNo valid device has been selected.').code, 'unknown-device');
    assert.strictEqual(diagnose('Could not select J-Link with specified S/N (123).\nGDBServer will be closed...\nCould not connect to J-Link.').code, 'no-probe');
    assert.strictEqual(diagnose('J-Link connection not established yet but required for command.\nConnecting to J-Link ...FAILED').code, 'no-probe');
    assert.strictEqual(diagnose('Connecting to target...\nCould not connect to target.\nPlease check power, connection and settings.').code, 'no-target');
    assert.strictEqual(diagnose('Verify failed @ address 0x08000000\nERROR: Verify failed.').code, 'failed');
    const devices = parseDeviceList([
        '"Manufacturer", "Device", "Core", {Flash areas}, {RAM areas}',
        '"Unspecified", "ARM7", "ARM7", {0x00000000, 0x00000000}, {0x00000000, 0x00000000}',
        '"ST", "STM32F407VG", "Cortex-M4", { {0x08000000, 0x00100000}, {0x1FFF7800, 0x00000210} }, {0x20000000, 0x00020000}',
        '"GigaDevice", "GD32F303CBT6", "Cortex-M4", {0x08000000, 0x00020000}, {0x20000000, 0x00008000}',
    ].join('\r\n'));
    assert.deepStrictEqual(devices, [
        { vendor: 'Unspecified', name: 'ARM7', core: 'ARM7' },
        { vendor: 'ST', name: 'STM32F407VG', core: 'Cortex-M4', flashStart: 0x08000000, flashSize: 0x100000 },
        { vendor: 'GigaDevice', name: 'GD32F303CBT6', core: 'Cortex-M4', flashStart: 0x08000000, flashSize: 0x20000 },
    ]);
    assert.strictEqual(suggestPrefix('STM32F4'), 'STM32F4');
    assert.strictEqual(suggestPrefix('STM32G0 (FLM)'), 'STM32G0');
    assert.strictEqual(suggestPrefix(undefined), undefined);
});

test('Intel HEX out of segments reads back the same, across 64 KB', () => {
    const data = Buffer.alloc(0x30, 0).map((_, i) => i);
    const input = [{ addr: 0x0800fff8, data: Buffer.from(data) }, { addr: 0x20000000, data: Buffer.from([1, 2, 3]) }];
    const hex = toIntelHex(input);
    assert.ok(hex.endsWith(':00000001FF\n'));
    assert.deepStrictEqual(parseIntelHex(hex), input);
    const fixture = segments();
    assert.deepStrictEqual(parseIntelHex(toIntelHex(fixture)), fixture);
});

test('J-Link GDB server: no memory map, no qCRC; checks over it, programFlash falls back to reading back', () => withEnv({}, async read => {
    assert.strictEqual(await getVersion(fake), '9.64');
    const server = await startGdbServer(fake, options);
    try {
        const rsp = await RspClient.connect('127.0.0.1', server.port);
        try {
            assert.deepStrictEqual(await rsp.flashRegions(), []);
            await checkReadable(rsp, segments());
            await assert.rejects(programFlash(rsp, segments()), (e: unknown) => e instanceof FlashError && e.code === 'no-driver');
        } finally {
            await rsp.close();
        }
    } finally {
        await server.stop();
    }
    assert.deepStrictEqual(read().find(e => e.tool === 'gdbserver').args.slice(0, 4), ['-nogui', '-singlerun', '-noir', '-nohalt']);
    // A memory map (a future J-Link?): programmed as over the network, J-Link's reset commands, verified by reading back
    process.env.FAKE_JLINK_MEMMAP = '1';
    const again = await startGdbServer(fake, options);
    try {
        const rsp = await RspClient.connect('127.0.0.1', again.port);
        try {
            const result = await programFlash(rsp, segments(), { reset: true, monitor: JLINK_RESET });
            assert.ok(result.bytes > 0);
        } finally {
            await rsp.close();
        }
    } finally {
        await again.stop();
    }
    const packets = read().filter(e => e.packet).map(e => e.packet);
    const hex = (s: string) => 'qRcmd,' + Buffer.from(s).toString('hex');
    for (const want of ['vFlashDone', hex('reset'), hex('halt'), hex('go')]) {
        assert.ok(packets.includes(want), want);
    }
    assert.ok(!packets.includes(hex('reset halt')), 'not OpenOCD\'s reset halt');
}));

test('J-Link GDB server: startup failures carry the reason', () => withEnv({}, async () => {
    for (const [fail, code] of [['no-probe', 'no-probe'], ['unknown-device', 'unknown-device']]) {
        process.env.FAKE_JLINK_FAIL = fail;
        await assert.rejects(startGdbServer(fake, options), (e: unknown) => e instanceof JLinkError && diagnose(e.output).code === code);
    }
    // Not there at all: an error at once, not a wait forever
    await assert.rejects(startGdbServer({ gdbServer: '/nonexistent/JLinkGDBServer', commander: '/nonexistent/JLinkExe' }, options, { timeoutMs: 60000 }),
        (e: unknown) => e instanceof JLinkError && /cannot run/.test(e.message));
}));

test('J-Link Commander: program and verify; failures; an unknown device does not hang', () => withEnv({}, async read => {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'jlink test '));  // A space: paths are quoted
    try {
        const image = segments();
        const hex = path.join(dir, 'image.hex');
        fs.writeFileSync(hex, toIntelHex(image));
        const bins = image.map((s, i) => {
            const file = path.join(dir, `segment${i}.bin`);
            fs.writeFileSync(file, s.data);
            return { file, addr: s.addr };
        });
        const output = await runCommander(fake, options, flashCommands(hex, bins));
        assert.match(output, /Verify successful/);
        const commands = read().filter(e => e.command).map(e => e.command);
        assert.deepStrictEqual(commands.map((c: string) => c.split(' ')[0]), ['r', 'h', 'loadfile', ...bins.map(() => 'verifybin'), 'r', 'g', 'exit']);

        process.env.FAKE_JLINK_VERIFY = 'fail';
        await assert.rejects(runCommander(fake, options, flashCommands(hex, bins)), (e: unknown) => e instanceof JLinkError && /Verify failed/.test(e.message));
        delete process.env.FAKE_JLINK_VERIFY;

        process.env.FAKE_JLINK_FAIL = 'no-probe';
        await assert.rejects(runCommander(fake, options, ['r', 'g']), (e: unknown) => e instanceof JLinkError && diagnose(e.output).code === 'no-probe');
        process.env.FAKE_JLINK_FAIL = 'unknown-device';
        const start = Date.now();
        await assert.rejects(runCommander(fake, options, ['r', 'g'], { timeoutMs: 20000 }), (e: unknown) => e instanceof JLinkError && diagnose(e.output).code === 'unknown-device');
        assert.ok(Date.now() - start < 10000, 'killed on the message, not at the timeout');
        // Hung: the timeout says so (not the last line, "Downloading file…")
        process.env.FAKE_JLINK_FAIL = 'hang';
        await assert.rejects(runCommander(fake, options, flashCommands(hex, bins), { timeoutMs: 1500 }),
            (e: unknown) => e instanceof JLinkError && /did not finish in 1\.5 s/.test(e.message));
        delete process.env.FAKE_JLINK_FAIL;

        const devices = await exportDeviceList(fake);
        assert.deepStrictEqual(devices.map(d => d.name), ['STM32F103C8', 'STM32F407VG', 'nRF52840_xxAA'], 'Cortex-M only');
    } finally {
        fs.rmSync(dir, { recursive: true, force: true });
    }
}));

test('J-Link: the probes plugged in (ShowEmuList, no connection)', () => withEnv({}, async read => {
    // V9.64's output with one plugged in
    assert.deepStrictEqual(parseEmuList('J-Link>ShowEmuList USB\r\nJ-Link[0]: Connection: USB, Serial number: 678839261, ProductName: J-Link-OB-STM32F072, Nickname: <not set>\r\n'),
        [{ serial: '678839261', product: 'J-Link-OB-STM32F072' }]);
    assert.deepStrictEqual(parseEmuList('J-Link>ShowEmuList USB\r\n\r\nScript processing completed.\r\n'), []);
    assert.deepStrictEqual((await listProbes(fake)).map(p => p.serial), ['678839261']);
    process.env.FAKE_JLINK_PROBES = '2';
    assert.deepStrictEqual((await listProbes(fake)).map(p => p.serial), ['678839261', '678839262']);
    delete process.env.FAKE_JLINK_PROBES;
    process.env.FAKE_JLINK_FAIL = 'no-probe';
    assert.deepStrictEqual(await listProbes(fake), []);
    assert.ok(read().filter(e => e.command).every(e => e.command === 'ShowEmuList USB' || e.command === 'exit'), 'nothing but the list');
}));
