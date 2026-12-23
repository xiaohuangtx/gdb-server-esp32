/**
 * Runs in VS Code's extension host (see run.ts): the extension against the
 * fake device, end to end. A plain runner: tests in order, the first failure
 * ends the run.
 */
import * as assert from 'assert';
import * as fs from 'fs';
import * as http from 'http';
import * as os from 'os';
import * as path from 'path';
import * as vscode from 'vscode';
import { parseIntelHex } from '../../src/core/image';
import { describeDebugFiles, saveConfiguration } from '../../src/debugFiles';
import type { Api } from '../../src/extension';
import { Firmware } from '../../src/firmware';

const ports = JSON.parse(process.env.GDBESP32_FAKE ?? '{}');

function fake(method: string, urlPath: string, body?: object): Promise<any> {
    return new Promise((resolve, reject) => {
        const data = body ? Buffer.from(JSON.stringify(body)) : undefined;
        const req = http.request({
            host: '127.0.0.1', port: ports.http, path: urlPath, method, agent: false,
            headers: data ? { 'Content-Type': 'application/json', 'Content-Length': data.length } : {},
        }, res => {
            const chunks: Buffer[] = [];
            res.on('data', c => chunks.push(c));
            res.on('end', () => {
                const text = Buffer.concat(chunks).toString();
                try {
                    resolve(JSON.parse(text));
                } catch {
                    resolve(text);
                }
            });
        });
        req.on('error', reject);
        req.end(data);
    });
}

async function waitFor<T>(what: string, check: () => Promise<T | undefined> | T | undefined, timeoutMs = 10000): Promise<T> {
    const end = Date.now() + timeoutMs;
    for (;;) {
        const value = await check();
        if (value) {
            return value;
        }
        if (Date.now() > end) {
            throw new Error(`timed out waiting for ${what}`);
        }
        await new Promise(resolve => setTimeout(resolve, 100));
    }
}

const barLabel = (item: vscode.StatusBarItem) => item.accessibilityInformation?.label ?? '';

const tests: Array<[string, (api: Api) => Promise<void>]> = [];
const it = (name: string, run: (api: Api) => Promise<void>) => tests.push([name, run]);

it('activates, takes the pinned debugger and goes live', async api => {
    const device = await waitFor('the device', () => api.manager.current);
    assert.strictEqual(device.host, '127.0.0.1');
    assert.strictEqual(device.gdbPort, ports.gdb);
    await waitFor('its status', () => device.status);
    await waitFor('the WebSocket', () => device.live);
    assert.strictEqual(device.status!.target.core, 'Cortex-M4');
    const commands = await vscode.commands.getCommands(true);
    for (const id of ['gdbEsp32.flash', 'gdbEsp32.openRtt', 'gdbEsp32.analyzeFault', 'gdbEsp32.selectDevice']) {
        assert.ok(commands.includes(id), id);
    }
});

it('applies the project\'s serial settings to the debugger', async () => {
    await waitFor('uart_baud 9600', async () => (await fake('GET', '/test/state')).config.uart_baud === 9600);
});

it('settings apply at once: the RTT search range (hex without 0x), the pinned port, the HTTP port', async api => {
    const cfg = () => vscode.workspace.getConfiguration('gdbEsp32');
    // Hex without 0x, as the setting's pattern allows: not decimal
    await cfg().update('rtt.searchRange', '20001000 8000', vscode.ConfigurationTarget.Workspace);
    try {
        await waitFor('the search range on the debugger', async () => {
            const config = (await fake('GET', '/test/state')).config;
            return config.rtt_search_start === 0x20001000 && config.rtt_search_size === 0x8000;
        });
    } finally {
        await cfg().update('rtt.searchRange', undefined, vscode.ConfigurationTarget.Workspace);
    }
    // Only the port of the pinned debugger changed
    const pinned = cfg().get<string>('device')!;
    await cfg().update('device', `127.0.0.1:${ports.gdb + 1000}`, vscode.ConfigurationTarget.Workspace);
    try {
        await waitFor('the new GDB port', () => api.manager.current?.gdbPort === ports.gdb + 1000 || undefined);
    } finally {
        await cfg().update('device', pinned, vscode.ConfigurationTarget.Workspace);
    }
    await waitFor('the GDB port back', () => api.manager.current?.gdbPort === ports.gdb || undefined);
    await waitFor('live again', () => api.manager.current?.live || undefined);
    // The HTTP port: the live connection moves at once (nobody there: not live), and back
    await cfg().update('ports.http', 1, vscode.ConfigurationTarget.Workspace);
    try {
        await waitFor('not live on the wrong port', () => !api.manager.current?.live || undefined, 5000);
    } finally {
        await cfg().update('ports.http', ports.http, vscode.ConfigurationTarget.Workspace);
    }
    await waitFor('live on the right port', () => api.manager.current?.live || undefined, 10000);
});

it('status bar and views show the debugger and its target', async api => {
    const item = api.statusBar.item;
    // Only an icon; what it means is in the tooltip and the accessibility label
    await waitFor('the status bar', () => barLabel(item).includes('STM32F4') || undefined);
    assert.strictEqual(item.text, '$(radio-tower)');
    assert.match(barLabel(item), /^GDB-ESP32: 127\.0\.0\.1 · STM32F4 · (running|运行中)$/);
    assert.match((item.tooltip as vscode.MarkdownString).value, /^\*\*127\.0\.0\.1 · STM32F4/);
    assert.strictEqual(item.backgroundColor, undefined);

    const roots = api.devicesView.getChildren();
    assert.strictEqual(roots.length, 1);
    const root = api.devicesView.getTreeItem(roots[0]);
    assert.strictEqual(root.contextValue, 'device.current');
    assert.strictEqual(root.collapsibleState, vscode.TreeItemCollapsibleState.Expanded);
    assert.match(String(root.description), /STM32F4/);
    const rows = api.devicesView.getChildren(roots[0]).map(n => api.devicesView.getTreeItem(n));
    const labels = rows.map(r => String(r.label));
    assert.ok(labels.includes('SWD') && labels.includes('GDB') && labels.includes('RTT'), labels.join(','));
    assert.ok(rows.some(r => String(r.description).includes('IDCODE 0x2BA01477')));

    const actions = api.actionsView.getChildren().map(a => api.actionsView.getTreeItem(a).command!.command);
    assert.deepStrictEqual(actions, ['gdbEsp32.flash', 'gdbEsp32.selectDebugFiles', 'gdbEsp32.selectSvdFile', 'gdbEsp32.reset', 'gdbEsp32.resetHalt', 'gdbEsp32.openRtt',
        'gdbEsp32.openUart', 'gdbEsp32.analyzeFault', 'gdbEsp32.openAdmin', 'gdbEsp32.openSettings']);

    // Held by CMSIS-DAP: yellow
    await fake('POST', '/test/set', { target: { external: true, external_host: 'Keil' } });
    await waitFor('the warning', () => item.backgroundColor !== undefined || undefined);
    assert.strictEqual(item.text, '$(lock)');
    assert.match(barLabel(item), /Keil/);
    await fake('POST', '/test/set', { target: { external: false } });
    await waitFor('back to normal', () => item.backgroundColor === undefined || undefined);
});

it('gdbEsp32.language: Chinese by default, switched at once', async api => {
    const label = (command: string) => {
        const action = api.actionsView.getChildren().find(a => api.actionsView.getTreeItem(a).command!.command === command)!;
        return String(api.actionsView.getTreeItem(action).label);
    };
    assert.strictEqual(label('gdbEsp32.reset'), '复位');
    const settings = vscode.workspace.getConfiguration('gdbEsp32');
    await settings.update('language', 'en', vscode.ConfigurationTarget.Workspace);
    try {
        await waitFor('English', () => label('gdbEsp32.reset') === 'Reset' || undefined);
        await waitFor('the status bar in English', () => /running$/.test(barLabel(api.statusBar.item)) || undefined);
    } finally {
        await settings.update('language', undefined, vscode.ConfigurationTarget.Workspace);
    }
    await waitFor('Chinese again', () => label('gdbEsp32.reset') === '复位' || undefined);
});

it('status changes arrive over the WebSocket', async api => {
    await fake('POST', '/test/set', { target: { state: 'halted' } });
    await waitFor('halted', () => api.manager.current!.status!.target.state === 'halted');
    await fake('POST', '/test/set', { target: { state: 'running' } });
    await waitFor('running', () => api.manager.current!.status!.target.state === 'running');
});

it('${command:gdbEsp32.gdbTarget} gives ip:port', async () => {
    assert.strictEqual(await vscode.commands.executeCommand('gdbEsp32.gdbTarget'), `127.0.0.1:${ports.gdb}`);
});

it('a gdb-esp32 launch configuration becomes a cortex-debug one', async () => {
    let captured: vscode.DebugConfiguration | undefined;
    const capture = vscode.debug.registerDebugConfigurationProvider('cortex-debug', {
        resolveDebugConfiguration(_folder, cfg) {
            captured = cfg;
            return undefined;  // Abort: no GDB here
        },
    });
    try {
        const folder = vscode.workspace.workspaceFolders![0];
        await vscode.debug.startDebugging(folder, {
            type: 'gdb-esp32', request: 'launch', name: 'test', executable: '${workspaceFolder}/build/app.elf', runToEntryPoint: 'main',
        });
        await waitFor('the resolved configuration', () => captured);
    } finally {
        capture.dispose();
    }
    assert.strictEqual(captured!.type, 'cortex-debug');
    assert.strictEqual(captured!.servertype, 'external');
    assert.strictEqual(captured!.gdbTarget, `127.0.0.1:${ports.gdb}`);
    assert.deepStrictEqual(captured!.overrideLaunchCommands, ['monitor reset halt', 'load', 'monitor reset halt', 'maintenance flush register-cache']);
    assert.deepStrictEqual(captured!.liveWatch, { enabled: true, samplesPerSecond: 4 });
    assert.strictEqual(captured!.runToEntryPoint, 'main');
    assert.strictEqual(captured!.gdbEsp32.host, '127.0.0.1');
    assert.strictEqual(captured!.device, undefined);
});

it('a Keil .axf without loadFile: GDB loads a hex of its load image, and the core is reset after loading', async () => {
    let captured: vscode.DebugConfiguration | undefined;
    const capture = vscode.debug.registerDebugConfigurationProvider('cortex-debug', {
        resolveDebugConfiguration(_folder, cfg) {
            captured = cfg;
            return undefined;
        },
    });
    try {
        await vscode.debug.startDebugging(vscode.workspace.workspaceFolders![0], {
            type: 'gdb-esp32', request: 'launch', name: 'keil', executable: '${workspaceFolder}/build/keil.axf', runToEntryPoint: 'main',
        });
        await waitFor('the resolved configuration', () => captured);
    } finally {
        capture.dispose();
    }
    const commands: string[] = captured!.overrideLaunchCommands;
    assert.strictEqual(commands.length, 4);
    assert.deepStrictEqual([commands[0], commands[2], commands[3]], ['monitor reset halt', 'monitor reset halt', 'maintenance flush register-cache']);
    const hex = /^load "(.+)"$/.exec(commands[1])![1];
    assert.ok(hex.endsWith('.hex') && !hex.includes('\\'), hex);
    // In the temp directory, one per user (not one shared by all users)
    assert.ok(hex.startsWith(path.join(os.tmpdir(), 'gdb-esp32-').replace(/\\/g, '/')), hex);
    // The flash image: code, then the initial values right after it (not at 0x20000000)
    const segments = parseIntelHex(fs.readFileSync(hex, 'latin1'));
    assert.deepStrictEqual(segments.map(s => [s.addr, s.data.length]), [[0x08000000, 0x50]]);
});

it('${workspaceFolder:name} is the folder; variables the plugin does not know are not "missing files"', async () => {
    const resolveWith = async (executable: string) => {
        let captured: vscode.DebugConfiguration | undefined;
        const capture = vscode.debug.registerDebugConfigurationProvider('cortex-debug', {
            resolveDebugConfiguration(_folder, cfg) {
                captured = cfg;
                return undefined;
            },
        });
        try {
            await vscode.debug.startDebugging(vscode.workspace.workspaceFolders![0], {
                type: 'gdb-esp32', request: 'launch', name: 'variables', executable,
            });
            return await waitFor(`the resolved configuration (${executable})`, () => captured);
        } finally {
            capture.dispose();
        }
    };
    // The Keil .axf found through the folder's name: GDB loads the hex of its load image
    const name = vscode.workspace.workspaceFolders![0].name;
    const keil = await resolveWith(`\${workspaceFolder:${name}}/build/keil.axf`);
    assert.match(keil.overrideLaunchCommands[1], /^load ".+\.hex"$/);
    // ${cwd}: VS Code's to resolve, no "does not exist" (and no launch.json rewritten)
    const other = await resolveWith('${cwd}/build/app.elf');
    assert.strictEqual(other.executable, '${cwd}/build/app.elf', 'passed on as it is (VS Code resolves it after)');
});

it('saving a configuration to launch.json keeps the others, the comments and the layout', async () => {
    const folder = vscode.workspace.workspaceFolders![0];
    const file = path.join(folder.uri.fsPath, '.vscode', 'launch.json');
    const original = [
        '{',
        '\t// Our notes',
        '\t"version": "0.2.0",',
        '\t"configurations": [',
        '\t\t// The old probe',
        '\t\t{ "type": "cortex-debug", "request": "launch", "name": "old", "servertype": "openocd" },',
        '\t\t// { "name": "disabled" },',
        '\t\t{ "type": "gdb-esp32", "request": "launch", "name": "Choose…", "executable": "", "__gdbEsp32Pick": "all" },',
        '\t\t{',
        '\t\t\t"type": "gdb-esp32", "request": "launch", "name": "mine",',
        '\t\t\t// Built by make',
        '\t\t\t"executable": "a.elf", // the ELF',
        '\t\t\t"loadFile": "a.hex"',
        '\t\t}',
        '\t]',
        '}',
    ].join('\n');
    fs.writeFileSync(file, original);
    const launch = () => vscode.workspace.getConfiguration('launch', folder.uri).get<any[]>('configurations', []);
    try {
        await waitFor('launch.json read', () => launch().length === 3 || undefined);
        // The actions view: the configuration with its files chosen, not the Run and Debug entry saved as it was
        assert.strictEqual(describeDebugFiles(), 'a.elf → a.hex');
        await saveConfiguration(folder, { type: 'gdb-esp32', request: 'launch', name: 'mine', executable: 'b.elf' });
        await saveConfiguration(folder, { type: 'gdb-esp32', request: 'launch', name: 'added', executable: 'c.elf' });
        const text = fs.readFileSync(file, 'utf8');
        for (const kept of ['// Our notes', '// The old probe', '// { "name": "disabled" },', '"servertype": "openocd" },',
            // Inside the one changed too
            '\t\t\t// Built by make\n\t\t\t"executable": "b.elf" // the ELF\n\t\t}']) {
            assert.ok(text.includes(kept), `${kept} in\n${text}`);
        }
        await waitFor('the configurations read again', () => launch().length === 4 || undefined);
        assert.deepStrictEqual(launch().map(c => [c.name, c.executable, c.loadFile]),
            [['old', undefined, undefined], ['Choose…', '', undefined], ['mine', 'b.elf', undefined], ['added', 'c.elf', undefined]]);
        assert.strictEqual(describeDebugFiles(), 'b.elf');
    } finally {
        // Through VS Code (the file is open there): as the other tests leave launch.json
        await vscode.workspace.getConfiguration('launch', folder.uri).update('configurations', undefined, vscode.ConfigurationTarget.WorkspaceFolder);
    }
});

it('loadFile: the load before debugging programs the hex', async () => {
    let captured: vscode.DebugConfiguration | undefined;
    const capture = vscode.debug.registerDebugConfigurationProvider('cortex-debug', {
        resolveDebugConfiguration(_folder, cfg) {
            captured = cfg;
            return undefined;
        },
    });
    const folder = vscode.workspace.workspaceFolders![0];
    try {
        await vscode.debug.startDebugging(folder, {
            type: 'gdb-esp32', request: 'launch', name: 'hex', executable: '${workspaceFolder}/build/app.elf', loadFile: '${workspaceFolder}/build/app.hex',
        });
        await waitFor('the resolved configuration', () => captured);
    } finally {
        capture.dispose();
    }
    const hex = path.join(folder.uri.fsPath, 'build', 'app.hex').replace(/\\/g, '/');
    assert.deepStrictEqual(captured!.overrideLaunchCommands, ['monitor reset halt', `load "${hex}"`, 'monitor reset halt', 'maintenance flush register-cache']);
    assert.strictEqual(captured!.loadFile, undefined);
    assert.strictEqual(captured!.executable, '${workspaceFolder}/build/app.elf');
});

it('an ELF from the Run and Debug list: the file to program comes from launch.json when it has one', async () => {
    let captured: vscode.DebugConfiguration | undefined;
    const capture = vscode.debug.registerDebugConfigurationProvider('cortex-debug', {
        resolveDebugConfiguration(_folder, cfg) {
            captured = cfg;
            return undefined;
        },
    });
    const folder = vscode.workspace.workspaceFolders![0];
    const launch = vscode.workspace.getConfiguration('launch', folder.uri);
    await launch.update('configurations', [{
        type: 'gdb-esp32', request: 'launch', name: 'saved', executable: '${workspaceFolder}/build/app.elf',
        loadFile: '${workspaceFolder}/build/app.hex', svdFile: 'chip.svd',
    }], vscode.ConfigurationTarget.WorkspaceFolder);
    try {
        // As the dynamic provider makes it
        await vscode.debug.startDebugging(folder, {
            type: 'gdb-esp32', request: 'launch', name: 'Debug build/app.elf', executable: '${workspaceFolder}/build/app.elf', __gdbEsp32Pick: 'loadFile',
        });
        await waitFor('the resolved configuration', () => captured);
    } finally {
        capture.dispose();
        await launch.update('configurations', undefined, vscode.ConfigurationTarget.WorkspaceFolder);
    }
    const hex = path.join(folder.uri.fsPath, 'build', 'app.hex').replace(/\\/g, '/');
    assert.deepStrictEqual(captured!.overrideLaunchCommands, ['monitor reset halt', `load "${hex}"`, 'monitor reset halt', 'maintenance flush register-cache']);
    assert.strictEqual(captured!.svdFile, 'chip.svd');
    assert.strictEqual(captured!.__gdbEsp32Pick, undefined);
});

it('a cortex-debug configuration aimed at a .local name gets the address', async () => {
    let captured: vscode.DebugConfiguration | undefined;
    const capture = vscode.debug.registerDebugConfigurationProvider('cortex-debug', {
        resolveDebugConfiguration(_folder, cfg) {
            captured = cfg;
            return undefined;
        },
    });
    try {
        await vscode.debug.startDebugging(vscode.workspace.workspaceFolders![0], {
            type: 'cortex-debug', request: 'launch', name: 'plain', servertype: 'external',
            gdbTarget: `gdb-test01.local:${ports.gdb}`, executable: '${workspaceFolder}/build/app.elf',
        });
        await waitFor('the resolved configuration', () => captured);
    } finally {
        capture.dispose();
    }
    assert.strictEqual(captured!.gdbTarget, `127.0.0.1:${ports.gdb}`, 'resolved by the extension\'s mDNS');
});

it('scan finds the debugger (mDNS)', async api => {
    await vscode.commands.executeCommand('gdbEsp32.scan');
    const found = api.manager.discovered.get('gdb-test01.local');
    assert.ok(found, 'listed');
    assert.strictEqual(found!.address, '127.0.0.1');
    assert.strictEqual(found!.status?.hostname, 'gdb-test01');
});

it('flashes a hex from the explorer, verified on the target', async () => {
    const folder = vscode.workspace.workspaceFolders![0].uri.fsPath;
    await vscode.commands.executeCommand('gdbEsp32.flash', vscode.Uri.file(path.join(folder, 'build', 'app.hex')));
    const state = await fake('GET', '/test/state');
    assert.ok(state.gdb_packets.includes('vFlashDone'), 'programmed');
    assert.ok(state.gdb_packets.some((p: string) => p.startsWith('qCRC:')), 'verified');
    const flash = await fake('GET', '/test/flash?addr=0x08000000&size=16');
    assert.notStrictEqual(flash.hex, 'ff'.repeat(16));
});

it('resets through the admin API', async () => {
    await vscode.commands.executeCommand('gdbEsp32.resetHalt');
    await waitFor('the reset', async () => (await fake('GET', '/test/state')).requests.includes('POST /api/target/reset'));
});

it('a real debug session: Cortex-Debug and GDB load through the debugger, RTT opens, GDB lets go at the end', async api => {
    if (!process.env.GDBESP32_REAL_GDB) {
        console.log('        (skipped: no GDB)');
        return;
    }
    await fake('POST', '/test/set', { gdb_log_clear: true });
    const started = new Promise<vscode.DebugSession>(resolve => {
        const listener = vscode.debug.onDidStartDebugSession(session => {
            listener.dispose();
            resolve(session);
        });
    });
    // Programmed from the hex (loadFile), as for a Keil project
    const ok = await vscode.debug.startDebugging(vscode.workspace.workspaceFolders![0], {
        type: 'gdb-esp32', request: 'launch', name: 'real', executable: '${workspaceFolder}/build/app.elf',
        loadFile: '${workspaceFolder}/build/app.hex', openRtt: true,
    });
    assert.ok(ok, 'started');
    const session = await started;
    assert.strictEqual(session.type, 'cortex-debug');
    await waitFor('GDB load to finish', async () => (await fake('GET', '/test/state')).gdb_packets.includes('vFlashDone'), 60000);
    await waitFor('the RTT terminal', () => vscode.window.terminals.find(t => t.name.startsWith('RTT')), 10000);
    await waitFor('GDB on the status', () => api.manager.current!.status?.gdb?.connected || undefined, 10000);
    const ended = new Promise<void>(resolve => {
        const listener = vscode.debug.onDidTerminateDebugSession(() => {
            listener.dispose();
            resolve();
        });
    });
    await vscode.debug.stopDebugging(session);
    await ended;
    await waitFor('GDB gone', async () => {
        const status = await api.manager.refreshStatus();
        return status && !status.gdb?.connected;
    }, 15000);
    // gdbEsp32.rtt.closeOnDebugStop (default): the session's RTT terminal went with it
    await waitFor('the RTT terminal closed', () => !vscode.window.terminals.some(t => t.name.startsWith('RTT')) || undefined, 5000);
});

it('a Keil .axf a preLaunchTask builds: GDB loads the hex of the built one (made after the task)', async api => {
    if (!process.env.GDBESP32_REAL_GDB) {
        console.log('        (skipped: no GDB)');
        return;
    }
    const folder = vscode.workspace.workspaceFolders![0];
    const built = path.join(folder.uri.fsPath, 'build', 'keil-built.axf');
    fs.rmSync(built, { force: true });
    // The "build": copies the Keil-like .axf into place (not there when the configuration is resolved)
    fs.writeFileSync(path.join(folder.uri.fsPath, '.vscode', 'tasks.json'), JSON.stringify({
        version: '2.0.0',
        tasks: [{
            label: 'build keil', type: 'process', command: process.execPath,
            args: ['-e', `require('fs').copyFileSync('build/keil.axf', 'build/keil-built.axf')`],
            options: { cwd: '${workspaceFolder}', env: { ELECTRON_RUN_AS_NODE: '1' } }, problemMatcher: [],
        }],
    }));
    await fake('POST', '/test/set', { gdb_log_clear: true });
    const started = new Promise<vscode.DebugSession>(resolve => {
        const listener = vscode.debug.onDidStartDebugSession(session => {
            listener.dispose();
            resolve(session);
        });
    });
    try {
        const ok = await vscode.debug.startDebugging(folder, {
            type: 'gdb-esp32', request: 'launch', name: 'keil task', executable: '${workspaceFolder}/build/keil-built.axf',
            preLaunchTask: 'build keil', openRtt: false, liveWatch: false,
        });
        assert.ok(ok, 'started');
        const session = await started;
        const commands: string[] = session.configuration.overrideLaunchCommands;
        const hex = /^load "(.+)"$/.exec(commands[1])![1];
        await waitFor('GDB load to finish', async () => (await fake('GET', '/test/state')).gdb_packets.includes('vFlashDone'), 60000);
        // Code, then the initial values right after it: the load image, not a plain "load" of the .axf
        assert.deepStrictEqual(parseIntelHex(fs.readFileSync(hex, 'latin1')).map(s => [s.addr, s.data.length]), [[0x08000000, 0x50]]);
        const ended = new Promise<void>(resolve => {
            const listener = vscode.debug.onDidTerminateDebugSession(() => {
                listener.dispose();
                resolve();
            });
        });
        await vscode.debug.stopDebugging(session);
        await ended;
        await waitFor('GDB gone', async () => {
            const status = await api.manager.refreshStatus();
            return status && !status.gdb?.connected;
        }, 15000);
    } finally {
        fs.rmSync(path.join(folder.uri.fsPath, '.vscode', 'tasks.json'), { force: true });
        fs.rmSync(built, { force: true });
    }
});

it('a Keil .axf built again by hand: starting the session\'s configuration again (restart to flash) loads the new build', async api => {
    if (!process.env.GDBESP32_REAL_GDB) {
        console.log('        (skipped: no GDB)');
        return;
    }
    const folder = vscode.workspace.workspaceFolders![0];
    const axf = path.join(folder.uri.fsPath, 'build', 'keil-rebuilt.axf');
    const elf = fs.readFileSync(path.join(folder.uri.fsPath, 'build', 'keil.axf'));
    fs.writeFileSync(axf, elf);
    /** Runs a session until GDB has loaded; its configuration and the first byte of the hex it loaded */
    const run = async (configuration: vscode.DebugConfiguration) => {
        await fake('POST', '/test/set', { gdb_log_clear: true });
        const started = new Promise<vscode.DebugSession>(resolve => {
            const listener = vscode.debug.onDidStartDebugSession(session => {
                listener.dispose();
                resolve(session);
            });
        });
        assert.ok(await vscode.debug.startDebugging(folder, configuration), 'started');
        const session = await started;
        await waitFor('GDB load to finish', async () => (await fake('GET', '/test/state')).gdb_packets.includes('vFlashDone'), 60000);
        const hex = /^load "(.+)"$/.exec(session.configuration.overrideLaunchCommands[1])![1];
        const first = parseIntelHex(fs.readFileSync(hex, 'latin1'))[0].data[0];
        const ended = new Promise<void>(resolve => {
            const listener = vscode.debug.onDidTerminateDebugSession(() => {
                listener.dispose();
                resolve();
            });
        });
        await vscode.debug.stopDebugging(session);
        await ended;
        await waitFor('GDB gone', async () => {
            const status = await api.manager.refreshStatus();
            return status && !status.gdb?.connected;
        }, 15000);
        return { configuration: session.configuration, first };
    };
    try {
        const before = await run({ type: 'gdb-esp32', request: 'launch', name: 'keil again', executable: axf, openRtt: false, liveWatch: false });
        // The build: the first byte of the first load segment changes
        const offset = elf.readUInt32LE(elf.readUInt32LE(28) + 4);
        elf[offset] ^= 0xff;
        fs.writeFileSync(axf, elf);
        const after = await run({ ...before.configuration });
        assert.strictEqual(after.first, before.first ^ 0xff, 'the new build was loaded');
    } finally {
        fs.rmSync(axf, { force: true });
    }
});

it('gdbEsp32.firmware: variables and globs; a file that is not there is an error, nothing else is flashed', async () => {
    const folder = vscode.workspace.workspaceFolders![0];
    const root = folder.uri.fsPath;
    const cfg = vscode.workspace.getConfiguration('gdbEsp32', folder.uri);
    const memento = { get: () => undefined, update: async () => undefined };
    const firmware = new Firmware({ workspaceState: memento } as unknown as vscode.ExtensionContext);
    // Asking the user instead of the error: a failure here, not a picker that waits forever
    firmware.pick = async () => {
        throw new Error('asked for a file');
    };
    const outside = fs.mkdtempSync(path.join(os.tmpdir(), 'gdbesp32-firmware-'));
    fs.writeFileSync(path.join(outside, 'other.hex'), ':00000001FF\n');
    process.env.GDBESP32_TEST_DIR = outside;
    const choose = async (value: string) => {
        await cfg.update('firmware', value, vscode.ConfigurationTarget.Workspace);
        return firmware.choose(false, folder);
    };
    const same = (actual: string | undefined, expected: string) => assert.strictEqual(fs.realpathSync(actual!), fs.realpathSync(expected));
    try {
        const hex = path.join(root, 'build', 'app.hex');
        for (const value of ['build/app.hex', '${workspaceFolder}/build/app.hex', 'build/*.hex', '${workspaceFolder}/build/*.hex', '**/app.{hex,ihex}']) {
            same(await choose(value), hex);
        }
        same(await choose('${env:GDBESP32_TEST_DIR}/other.hex'), path.join(outside, 'other.hex'));
        for (const value of ['build/no.hex', '${workspaceFolder}/build/no.hex', '${workspaceFolder}/build/no*.hex', '${env:GDBESP32_TEST_DIR}/no.hex']) {
            await assert.rejects(choose(value), /gdbEsp32\.firmware/, value);
        }
    } finally {
        await cfg.update('firmware', undefined, vscode.ConfigurationTarget.Workspace);
        delete process.env.GDBESP32_TEST_DIR;
        fs.rmSync(outside, { recursive: true, force: true });
    }
});

it('Flash programs the launch configuration\'s file: the ELF, or the loadFile when set', async api => {
    const folder = vscode.workspace.workspaceFolders![0];
    const launch = vscode.workspace.getConfiguration('launch', folder.uri);
    const description = (command: string) => {
        const action = api.actionsView.getChildren().find(a => api.actionsView.getTreeItem(a).command!.command === command)!;
        return String(api.actionsView.getTreeItem(action).description);
    };
    const configuration = { type: 'gdb-esp32', request: 'launch', name: 'GDB-ESP32', executable: '${workspaceFolder}/build/app.elf' };
    try {
        // No loadFile: the ELF itself, though a hex of the same build is next to it
        await launch.update('configurations', [configuration], vscode.ConfigurationTarget.WorkspaceFolder);
        await waitFor('the debug files in the actions view', () => description('gdbEsp32.selectDebugFiles') === 'app.elf' || undefined);
        await vscode.commands.executeCommand('gdbEsp32.flash');
        assert.strictEqual(description('gdbEsp32.flash'), 'app.elf');

        await launch.update('configurations', [{ ...configuration, loadFile: '${workspaceFolder}/build/app.hex' }], vscode.ConfigurationTarget.WorkspaceFolder);
        await waitFor('the hex in the actions view', () => description('gdbEsp32.selectDebugFiles') === 'app.elf → app.hex' || undefined);
        await fake('POST', '/test/set', { gdb_log_clear: true });
        await vscode.commands.executeCommand('gdbEsp32.flash');
        assert.strictEqual(description('gdbEsp32.flash'), 'app.hex');
        assert.ok((await fake('GET', '/test/state')).gdb_packets.includes('vFlashDone'), 'programmed');
    } finally {
        await launch.update('configurations', undefined, vscode.ConfigurationTarget.WorkspaceFolder);
    }
});

it('RTT terminal: shows the output, sends a typed line', async api => {
    await vscode.commands.executeCommand('gdbEsp32.openRtt');
    await waitFor('the RTT connection', async () => (await fake('GET', '/test/state')).rtt_connections > 0);
    const terminal = await waitFor('the terminal', () => vscode.window.terminals.find(t => t.name.startsWith('RTT')));
    await new Promise(resolve => setTimeout(resolve, 300));
    terminal.sendText('help', true);
    await waitFor('the line', async () => (await fake('GET', '/test/state')).rtt_received === 'help\n');
    assert.ok(api.terminals.active(), 'the active terminal is ours');
});

it('serial terminal: hex mode sends bytes', async api => {
    await vscode.commands.executeCommand('gdbEsp32.openUart');
    await waitFor('the serial connection', async () => (await fake('GET', '/test/state')).uart_connections > 0);
    const terminal = await waitFor('the terminal', () => vscode.window.terminals.find(t => t.name.includes('127.0.0.1') && t !== vscode.window.terminals.find(x => x.name.startsWith('RTT'))));
    terminal.show();
    await waitFor('active', () => api.terminals.active());
    await vscode.commands.executeCommand('gdbEsp32.toggleHex');
    terminal.sendText('41 42 0d', true);
    await waitFor('the bytes', async () => (await fake('GET', '/test/state')).uart_received === 'AB\r');
});

it('another RTT client taking over: the terminal waits, Enter takes it back', async () => {
    const before = (await fake('GET', '/test/state')).rtt_connections;
    await fake('POST', '/test/set', { rtt_taken: true });
    await new Promise(resolve => setTimeout(resolve, 1500));
    assert.strictEqual((await fake('GET', '/test/state')).rtt_connections, before, 'no reconnect by itself');
    await fake('POST', '/test/set', { rtt_taken: false });
    await vscode.commands.executeCommand('workbench.action.terminal.focus');
    const rtt = vscode.window.terminals.find(t => t.name.startsWith('RTT'))!;
    rtt.show();
    rtt.sendText('', true);
    await waitFor('the new connection', async () => (await fake('GET', '/test/state')).rtt_connections > before);
});

it('a fault: notified, analyzed, the line marked in the source', async api => {
    let notified = false;
    const listener = api.manager.onFault(() => {
        notified = true;
    });
    // PC in compute() (src/a.c:8), LR after a call in helper()
    const report = {
        fault: true, exception: 3, exception_name: 'HardFault', lockup: false, at_entry: true, source: 'gdb', age: 0,
        frame: { r0: 0, r1: 0, r2: 0, r3: 0, r12: 0, lr: 0x08000021, pc: 0x08000078, xpsr: 0x61000000, sp: 0x20001000, psp: false, exception: 0 },
        status: { cfsr: 0x8200, hfsr: 0x40000000, mmfar: 0, bfar: 0x30000000 },
        findings: [{ code: 'forced', extra: 0 }, { code: 'preciserr', address: 0x30000000, extra: 0 }],
    };
    try {
        await fake('POST', '/test/set', { fault: report, target: { fault: 3, fault_seq: 1 } });
        await waitFor('the fault event', () => notified);
    } finally {
        listener.dispose();
    }
    await waitFor('a red status bar', () => /HardFault/.test(barLabel(api.statusBar.item)) || undefined);
    assert.strictEqual(api.statusBar.item.text, '$(error)');
    assert.ok(api.statusBar.item.backgroundColor, 'error background');
    assert.strictEqual((api.statusBar.item.command as string), 'gdbEsp32.analyzeFault');
    await vscode.commands.executeCommand('gdbEsp32.analyzeFault');
    const marked = await waitFor('a diagnostic', () => vscode.languages.getDiagnostics()
        .find(([uri, list]) => uri.fsPath.endsWith('a.c') && list.some(d => d.source === 'GDB-ESP32')));
    const diagnostic = marked[1].find(d => d.severity === vscode.DiagnosticSeverity.Error)!;
    assert.strictEqual(diagnostic.range.start.line, 7, 'a.c:8');
    assert.match(diagnostic.message, /HardFault/);
    const doc = await vscode.workspace.openTextDocument(vscode.Uri.from({ scheme: 'gdb-esp32-fault', path: '/fault-report.md' }));
    assert.match(doc.getText(), /# HardFault/);
    assert.match(doc.getText(), /`compute`/);
    assert.match(doc.getText(), /\[a\.c:8\]\(file:/);
    await fake('POST', '/test/set', { fault: null, target: { fault: 0 } });
});

it('admin password: the status says so, a saved password lets it in', async api => {
    const device = api.manager.current!;
    await fake('POST', '/test/set', { password: 'pw' });
    await api.manager.refreshStatus(device).catch(() => undefined);
    assert.strictEqual(device.problem, 'auth');
    await api.manager.setPassword(device.key, 'pw');
    await api.manager.refreshStatus(device);
    assert.strictEqual(device.problem, undefined);
    await fake('POST', '/test/set', { password: '' });
    await api.manager.setPassword(device.key, undefined);
    // The live connection may have asked for it meanwhile
    await vscode.commands.executeCommand('workbench.action.closeQuickOpen');
});

// ---------------------------------------------------------------- USB (a fake OpenOCD, see run.ts)

function openocdLog(): any[] {
    const file = process.env.FAKE_OPENOCD_LOG!;
    return fs.existsSync(file) ? fs.readFileSync(file, 'utf8').trim().split('\n').filter(Boolean).map(l => JSON.parse(l)) : [];
}

it('USB: chosen, the status bar and views say so', async api => {
    await api.manager.setTransport('usb');
    assert.strictEqual(api.statusBar.item.text, '$(plug)');
    assert.strictEqual(barLabel(api.statusBar.item), 'GDB-ESP32: USB · stm32f4x');
    const roots = api.devicesView.getChildren();
    assert.strictEqual(roots[0].kind, 'usb');
    const rows = api.devicesView.getChildren(roots[0]).map(n => api.devicesView.getTreeItem(n));
    assert.ok(rows.some(r => r.description === 'target/stm32f4x.cfg'));
    const actions = api.actionsView.getChildren().map(a => api.actionsView.getTreeItem(a).command!.command);
    assert.deepStrictEqual(actions, ['gdbEsp32.flash', 'gdbEsp32.selectDebugFiles', 'gdbEsp32.selectSvdFile', 'gdbEsp32.reset', 'gdbEsp32.resetHalt', 'gdbEsp32.selectUsbTarget', 'gdbEsp32.openSettings']);
});

it('USB: a gdb-esp32 configuration becomes a cortex-debug one for OpenOCD', async () => {
    let captured: vscode.DebugConfiguration | undefined;
    const capture = vscode.debug.registerDebugConfigurationProvider('cortex-debug', {
        resolveDebugConfiguration(_folder, cfg) {
            captured = cfg;
            return undefined;
        },
    });
    try {
        await vscode.debug.startDebugging(vscode.workspace.workspaceFolders![0], {
            // Empty: not set, the setting's (not a picker that never takes)
            type: 'gdb-esp32', request: 'launch', name: 'usb', executable: '${workspaceFolder}/build/app.elf', openocdTarget: '',
        });
        await waitFor('the resolved configuration', () => captured);
    } finally {
        capture.dispose();
    }
    const c = captured!;
    assert.strictEqual(c.servertype, 'openocd');
    assert.deepStrictEqual(c.configFiles, ['target/stm32f4x.cfg']);
    assert.strictEqual(c.openOCDPreConfigLaunchCommands[0], 'source [find interface/cmsis-dap.cfg]');
    assert.ok(c.openOCDPreConfigLaunchCommands.includes('adapter speed 4000'));
    assert.ok(c.openOCDLaunchCommands[0].includes('gdb-detach'));
    assert.deepStrictEqual(c.overrideLaunchCommands, ['monitor reset halt', 'load', 'monitor reset halt', 'maintenance flush register-cache']);
    assert.strictEqual(c.gdbTarget, undefined);
    assert.ok(!c.rttConfig?.enabled, 'no _SEGGER_RTT in this firmware: no RTT');
    assert.strictEqual(c.gdbEsp32.transport, 'usb');
    assert.strictEqual(c.transport, undefined);
});

it('USB: flashes through OpenOCD\'s GDB server, verified', async () => {
    const before = openocdLog().length;
    const folder = vscode.workspace.workspaceFolders![0].uri.fsPath;
    await vscode.commands.executeCommand('gdbEsp32.flash', vscode.Uri.file(path.join(folder, 'build', 'app.hex')));
    const entries = openocdLog().slice(before);
    const args: string[] = entries.find(e => e.args)!.args;
    assert.ok(args.includes('target/stm32f4x.cfg'));
    const packets = entries.filter(e => e.packet).map(e => e.packet);
    assert.ok(packets.includes('vFlashDone'), 'programmed');
    assert.ok(packets.some((p: string) => p.startsWith('qCRC:')), 'verified');
});

it('USB: resets through OpenOCD', async () => {
    const before = openocdLog().length;
    await vscode.commands.executeCommand('gdbEsp32.reset');
    const args: string[] = openocdLog().slice(before).find(e => e.args)!.args;
    assert.ok(args.includes('reset run'));
});

it('USB: choosing it looks for the debugger (not silent without one)', async api => {
    let before = openocdLog().length;
    await vscode.commands.executeCommand('gdbEsp32.useUsb');
    assert.strictEqual(api.manager.transport, 'usb');
    const args: string[] = openocdLog().slice(before).find(e => e.args)!.args;
    assert.ok(!args.includes('-f') && args.includes('init'), 'opens the probe only, no target config');
    // Not there: a warning that waits for "Retry", so not awaited
    process.env.FAKE_OPENOCD_FAIL = 'no-probe';
    try {
        before = openocdLog().length;
        void vscode.commands.executeCommand('gdbEsp32.useUsb');
        await waitFor('OpenOCD run', () => openocdLog().slice(before).some(e => e.args) || undefined);
    } finally {
        delete process.env.FAKE_OPENOCD_FAIL;
    }
});

it('USB: picking a network debugger switches back', async api => {
    await api.manager.use({ host: '127.0.0.1', port: ports.gdb });
    assert.strictEqual(api.manager.transport, 'network');
    await waitFor('the network status bar', () => /STM32F4/.test(barLabel(api.statusBar.item)) || undefined);
});

// ---------------------------------------------------------------- J-Link (fake SEGGER tools, see run.ts)

function jlinkLog(): any[] {
    const file = process.env.FAKE_JLINK_LOG!;
    return fs.existsSync(file) ? fs.readFileSync(file, 'utf8').trim().split('\n').filter(Boolean).map(l => JSON.parse(l)) : [];
}

it('J-Link: chosen, the status bar and views say so', async api => {
    await api.manager.setTransport('jlink');
    assert.strictEqual(api.statusBar.item.text, '$(debug-alt)');
    assert.strictEqual(barLabel(api.statusBar.item), 'GDB-ESP32: J-Link · STM32F407VG');
    const roots = api.devicesView.getChildren();
    assert.strictEqual(roots[0].kind, 'jlink');
    const rows = api.devicesView.getChildren(roots[0]).map(n => api.devicesView.getTreeItem(n));
    assert.ok(rows.some(r => r.description === 'STM32F407VG'));
    const actions = api.actionsView.getChildren().map(a => api.actionsView.getTreeItem(a).command!.command);
    assert.deepStrictEqual(actions, ['gdbEsp32.flash', 'gdbEsp32.selectDebugFiles', 'gdbEsp32.selectSvdFile', 'gdbEsp32.reset', 'gdbEsp32.resetHalt', 'gdbEsp32.selectJlinkDevice', 'gdbEsp32.openSettings']);
});

it('J-Link: a gdb-esp32 configuration becomes a cortex-debug one for J-Link', async () => {
    let captured: vscode.DebugConfiguration | undefined;
    const capture = vscode.debug.registerDebugConfigurationProvider('cortex-debug', {
        resolveDebugConfiguration(_folder, cfg) {
            captured = cfg;
            return undefined;
        },
    });
    try {
        await vscode.debug.startDebugging(vscode.workspace.workspaceFolders![0], {
            // Empty: not set, the setting's (not a picker that never takes)
            type: 'gdb-esp32', request: 'launch', name: 'jlink', executable: '${workspaceFolder}/build/app.elf', jlinkDevice: '',
        });
        await waitFor('the resolved configuration', () => captured);
    } finally {
        capture.dispose();
    }
    const c = captured!;
    assert.strictEqual(c.servertype, 'jlink');
    assert.strictEqual(c.device, 'STM32F407VG', 'the chip, not our network "device"');
    assert.strictEqual(c.interface, 'swd');
    assert.deepStrictEqual(c.serverArgs, ['-speed', '4000']);
    assert.deepStrictEqual(c.overrideLaunchCommands, ['monitor reset', 'monitor halt', 'load', 'monitor reset', 'monitor halt', 'maintenance flush register-cache']);
    assert.deepStrictEqual(c.overrideResetCommands, ['monitor reset', 'monitor halt']);
    assert.strictEqual(c.gdbTarget, undefined);
    assert.strictEqual(c.gdbEsp32.transport, 'jlink');
    assert.strictEqual(c.transport, undefined);
    assert.strictEqual(c.jlinkDevice, undefined);
});

it('J-Link: flashes through Commander after checking over the GDB server, verified', async () => {
    const before = jlinkLog().length;
    const folder = vscode.workspace.workspaceFolders![0].uri.fsPath;
    await vscode.commands.executeCommand('gdbEsp32.flash', vscode.Uri.file(path.join(folder, 'build', 'app.hex')));
    const entries = jlinkLog().slice(before);
    const server: string[] = entries.find(e => e.tool === 'gdbserver')!.args;
    assert.strictEqual(server[server.indexOf('-device') + 1], 'STM32F407VG');
    assert.ok(entries.some(e => e.packet === 'm8000000,4'), 'read protection checked');
    const commands: string[] = entries.filter(e => e.command).map(e => e.command.split(' ')[0]);
    assert.deepStrictEqual(commands.filter(c => c !== 'verifybin'), ['r', 'h', 'loadfile', 'r', 'g', 'exit']);
    assert.ok(commands.includes('verifybin'), 'verified');
});

it('J-Link: protected ranges cannot be checked: nothing is flashed', async () => {
    const cfg = vscode.workspace.getConfiguration('gdbEsp32');
    await cfg.update('flash.keepRanges', ['0x08000000-0x08000400'], vscode.ConfigurationTarget.Workspace);
    try {
        const before = jlinkLog().length;
        const folder = vscode.workspace.workspaceFolders![0].uri.fsPath;
        await vscode.commands.executeCommand('gdbEsp32.flash', vscode.Uri.file(path.join(folder, 'build', 'app.hex')));
        const entries = jlinkLog().slice(before);
        assert.ok(entries.some(e => e.tool === 'gdbserver'), 'checked first');
        assert.ok(!entries.some(e => e.command?.startsWith('loadfile')), 'not programmed');
    } finally {
        await cfg.update('flash.keepRanges', undefined, vscode.ConfigurationTarget.Workspace);
    }
});

it('J-Link: resets through Commander', async () => {
    const before = jlinkLog().length;
    await vscode.commands.executeCommand('gdbEsp32.resetHalt');
    const commands = jlinkLog().slice(before).filter(e => e.command).map(e => e.command);
    assert.deepStrictEqual(commands, ['exec SetRestartOnClose = 0', 'r', 'h', 'exit'], 'stays halted after Commander exits');
});

it('J-Link: choosing it looks for the J-Link (not silent without one)', async api => {
    let before = jlinkLog().length;
    await vscode.commands.executeCommand('gdbEsp32.useJlink');
    assert.strictEqual(api.manager.transport, 'jlink');
    assert.deepStrictEqual(jlinkLog().slice(before).filter(e => e.command).map(e => e.command), ['ShowEmuList USB', 'exit']);
    // None plugged in: a warning that waits for "Retry", so not awaited
    process.env.FAKE_JLINK_FAIL = 'no-probe';
    try {
        before = jlinkLog().length;
        void vscode.commands.executeCommand('gdbEsp32.useJlink');
        await waitFor('the J-Links listed', () => jlinkLog().slice(before).some(e => e.command === 'exit') || undefined);
    } finally {
        delete process.env.FAKE_JLINK_FAIL;
    }
});

it('J-Link: picking a network debugger switches back', async api => {
    await api.manager.use({ host: '127.0.0.1', port: ports.gdb });
    assert.strictEqual(api.manager.transport, 'network');
    await waitFor('the network status bar', () => /STM32F4/.test(barLabel(api.statusBar.item)) || undefined);
});

it('transport: picking one wins over gdbEsp32.transport set to another', async api => {
    const cfg = () => vscode.workspace.getConfiguration('gdbEsp32', vscode.workspace.workspaceFolders![0]);
    await cfg().update('transport', 'network', vscode.ConfigurationTarget.Workspace);
    try {
        await api.manager.setTransport('jlink');
        assert.strictEqual(api.manager.transport, 'jlink');
        assert.strictEqual(cfg().inspect<string>('transport')!.workspaceValue, 'jlink');
        await api.manager.use({ host: '127.0.0.1', port: ports.gdb });
        assert.strictEqual(api.manager.transport, 'network');
        assert.strictEqual(cfg().inspect<string>('transport')!.workspaceValue, 'network');
    } finally {
        await cfg().update('transport', undefined, vscode.ConfigurationTarget.Workspace);
    }
    // The user's setting (every workspace): hidden in this one, not changed
    await cfg().update('transport', 'usb', vscode.ConfigurationTarget.Global);
    try {
        assert.strictEqual(api.manager.transport, 'usb');
        await api.manager.use({ host: '127.0.0.1', port: ports.gdb });
        assert.strictEqual(api.manager.transport, 'network');
        assert.strictEqual(cfg().inspect<string>('transport')!.globalValue, 'usb', 'other workspaces keep theirs');
        assert.strictEqual(cfg().inspect<string>('transport')!.workspaceValue, 'network');
    } finally {
        await cfg().update('transport', undefined, vscode.ConfigurationTarget.Global);
        await cfg().update('transport', undefined, vscode.ConfigurationTarget.Workspace);
    }
});

export async function run(): Promise<void> {
    const extension = vscode.extensions.getExtension<Api>('xiaohuangtx.gdb-esp32');
    assert.ok(extension, 'extension installed');
    const api = await extension!.activate();
    let failed = 0;
    for (const [name, test] of tests) {
        const start = Date.now();
        try {
            await test(api);
            console.log(`  ok    ${name} (${Date.now() - start} ms)`);
        } catch (error) {
            failed++;
            console.log(`  FAIL  ${name}\n${(error as Error).stack}`);
            break;
        }
    }
    if (failed) {
        throw new Error(`${failed} test(s) failed`);
    }
    console.log(`${tests.length} VS Code tests passed`);
}
