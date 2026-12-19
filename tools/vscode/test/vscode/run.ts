/**
 * Runs test/vscode/suite.ts inside VS Code (the extension development host),
 * against the fake device. Cortex-Debug (a dependency) is copied from the
 * local VS Code's extensions when there, else installed from the marketplace.
 *
 *   npm run test:vscode
 *   VSCODE_PATH=<Code.exe>   use this VS Code instead of downloading one
 *   GDBESP32_TEST_GDB=<gdb>  the GDB for the real debug session test (default
 *                            arm-none-eabi-gdb; skipped when there is none)
 */
import * as cp from 'child_process';
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import { downloadAndUnzipVSCode, resolveCliArgsFromVSCodeExecutablePath, runTests } from '@vscode/test-electron';
import { FakeDevice, ROOT, keilLikeElf } from '../unit/helpers';

const CORTEX_DEBUG = ['marus25.cortex-debug', 'mcu-debug.debug-tracker-vscode', 'mcu-debug.memory-view',
    'mcu-debug.rtos-views', 'mcu-debug.peripheral-viewer'];

function copyLocalExtensions(target: string): boolean {
    const source = path.join(os.homedir(), '.vscode', 'extensions');
    if (!fs.existsSync(source)) {
        return false;
    }
    const names = fs.readdirSync(source);
    const found = CORTEX_DEBUG.map(id => names.filter(n => n.toLowerCase().startsWith(id + '-')).sort().pop());
    if (found.some(n => !n)) {
        return false;
    }
    for (const name of found) {
        fs.cpSync(path.join(source, name!), path.join(target, name!), { recursive: true });
    }
    return true;
}

async function main(): Promise<void> {
    const executable = process.env.VSCODE_PATH ?? await downloadAndUnzipVSCode('stable');
    const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'gdbesp32-vscode-'));
    const extensions = path.join(temp, 'extensions');
    fs.mkdirSync(extensions);
    if (!copyLocalExtensions(extensions)) {
        const [cli, ...args] = resolveCliArgsFromVSCodeExecutablePath(executable);
        cp.spawnSync(cli, [...args, '--extensions-dir', extensions, '--install-extension', 'marus25.cortex-debug'],
            { stdio: 'inherit', shell: process.platform === 'win32' });
    }

    const device = await FakeDevice.start();
    // The workspace: firmware and sources from the skill's fixtures, settings aimed at the fake device
    const workspace = path.join(temp, 'workspace');
    const fixtures = path.join(ROOT, '..', 'skill', 'tests', 'fixtures');
    fs.mkdirSync(path.join(workspace, 'build'), { recursive: true });
    fs.mkdirSync(path.join(workspace, '.vscode'));
    fs.copyFileSync(path.join(fixtures, 'd2_O0.elf'), path.join(workspace, 'build', 'app.elf'));
    fs.copyFileSync(path.join(fixtures, 'expected', 'd2_O0.hex'), path.join(workspace, 'build', 'app.hex'));
    const now = Date.now() / 1000;
    fs.utimesSync(path.join(workspace, 'build', 'app.elf'), now, now);
    fs.utimesSync(path.join(workspace, 'build', 'app.hex'), now, now);
    fs.cpSync(path.join(fixtures, 'src'), path.join(workspace, 'src'), { recursive: true });
    // A Keil .axf: GDB's load of it would miss the RW data's initial values
    fs.writeFileSync(path.join(workspace, 'build', 'keil.axf'), keilLikeElf().elf);
    const gdb = process.env.GDBESP32_TEST_GDB ?? 'arm-none-eabi-gdb';
    const hasGdb = cp.spawnSync(gdb, ['--version'], { stdio: 'ignore' }).status === 0;
    if (!hasGdb) {
        console.log(`No ${gdb}: the real debug session test is skipped`);
    }
    fs.writeFileSync(path.join(workspace, '.vscode', 'settings.json'), JSON.stringify({
        'gdbEsp32.device': `127.0.0.1:${device.ports.gdb}`,
        'gdbEsp32.ports.http': device.ports.http,
        'gdbEsp32.ports.rtt': device.ports.rtt,
        'gdbEsp32.ports.uart': device.ports.uart,
        'gdbEsp32.rtt.openOnDebug': false,
        'gdbEsp32.uart.baud': 9600,
        'gdbEsp32.usb.target': 'target/stm32f4x.cfg',
        'gdbEsp32.jlink.device': 'STM32F407VG',
        ...(hasGdb ? { 'cortex-debug.gdbPath': gdb } : {}),
    }, null, 2));

    try {
        await runTests({
            vscodeExecutablePath: executable,
            extensionDevelopmentPath: ROOT,
            extensionTestsPath: path.join(__dirname, 'suite.js'),
            launchArgs: [workspace, '--extensions-dir', extensions, '--user-data-dir', path.join(temp, 'user'),
                '--disable-workspace-trust', '--skip-welcome', '--skip-release-notes', '--disable-telemetry'],
            extensionTestsEnv: {
                GDBESP32_FAKE: JSON.stringify(device.ports), GDBESP32_MDNS: `127.0.0.1:${device.ports.mdns}`,
                GDBESP32_REAL_GDB: hasGdb ? '1' : '',
                // USB: a fake OpenOCD (Python) instead of the real one, and where it logs
                GDBESP32_FAKE_OPENOCD: path.join(ROOT, 'test', 'fake_openocd.py'),
                FAKE_OPENOCD_LOG: path.join(temp, 'openocd.jsonl'),
                // J-Link: fake SEGGER tools (Python), and where they log
                GDBESP32_FAKE_JLINK: path.join(ROOT, 'test', 'fake_jlink.py'),
                FAKE_JLINK_LOG: path.join(temp, 'jlink.jsonl'),
            },
        });
    } finally {
        device.stop();
        try {
            fs.rmSync(temp, { recursive: true, force: true });
        } catch {
            // VS Code may still hold a file for a moment
        }
    }
}

main().catch(error => {
    console.error(error);
    process.exit(1);
});
