/**
 * A SEGGER J-Link probe, with SEGGER's own tools on this computer: the J-Link
 * GDB Server (JLinkGDBServerCL) for debugging and the checks before
 * flashing, J-Link Commander (JLink.exe) to program and reset.
 *
 * Its GDB server has no memory map and no qCRC (qSupported says
 * "qXfer:memory-map:read-"; checked with V9.64): flashing goes through
 * Commander's loadfile and verifybin, the read protection check through the
 * GDB server's memory reads.
 */
import { ChildProcess, execFile, spawn } from 'child_process';
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import { freePort } from './net';

export interface JLinkOptions {
    device: string;        // J-Link's device name: "STM32F407VG"
    speed: number;         // kHz
    serial?: string;       // The probe's serial number, when several are plugged in
}

/** Where SEGGER's tools are; arguments before ours (tests run a fake through Python) */
export interface JLinkTools {
    gdbServer: string;
    commander: string;
    gdbServerPrefix?: string[];
    commanderPrefix?: string[];
}

export const GDB_SERVER_NAME = process.platform === 'win32' ? 'JLinkGDBServerCL.exe' : 'JLinkGDBServerCLExe';
export const COMMANDER_NAME = process.platform === 'win32' ? 'JLink.exe' : 'JLinkExe';

/** The GDB server's monitor commands: "reset" halts, "reset halt" is not one of them */
export const JLINK_RESET = { resetHalt: ['reset', 'halt'], resetRun: ['reset', 'go'] };

/** SEGGER's install folders, newest first where there are several */
export function defaultDirs(platform = process.platform, env = process.env): string[] {
    if (platform === 'win32') {
        return [env.ProgramFiles ?? 'C:\\Program Files', env['ProgramFiles(x86)'] ?? 'C:\\Program Files (x86)']
            .map(base => path.join(base, 'SEGGER', 'JLink'));
    }
    if (platform === 'darwin') {
        return ['/Applications/SEGGER/JLink'];
    }
    return ['/opt/SEGGER/JLink'];
}

/** The tools in a folder, if both are there */
export function toolsIn(dir: string): JLinkTools | undefined {
    const gdbServer = path.join(dir, GDB_SERVER_NAME);
    const commander = path.join(dir, COMMANDER_NAME);
    return fs.existsSync(gdbServer) && fs.existsSync(commander) ? { gdbServer, commander } : undefined;
}

/** "9.64" from "SEGGER J-Link Commander V9.64 (Compiled ...)" or the GDB server's banner */
export function parseVersion(text: string): string | undefined {
    return /SEGGER J-Link (?:Commander|GDB Server)\s+V(\d+\.\d+[a-z]?)/.exec(text)?.[1];
}

/** Cortex-Debug's J-Link support and the options used here are there since V7 */
export function versionOk(version: string): boolean {
    return parseInt(version, 10) >= 7;
}

export class JLinkError extends Error {
    constructor(message: string, readonly output: string) {
        super(message);
        this.name = 'JLinkError';
    }
}

export type JLinkProblem = 'no-probe' | 'unknown-device' | 'no-target' | 'failed' | 'other';

/** What went wrong, from the output of either tool: a reason code and its line */
export function diagnose(output: string): { code: JLinkProblem; line: string } {
    const lines = output.split(/\r?\n/).map(l => l.trim()).filter(Boolean);
    const find = (pattern: RegExp) => lines.find(l => pattern.test(l));
    const checks: Array<[JLinkProblem, RegExp]> = [
        // Before no-target: the GDB server says "Could not connect to target" after this too
        ['unknown-device', /Failed to get index for device name|is unknown to this software version|No valid device has been selected/i],
        ['no-probe', /Could not select J-Link with specified S\/N|Could not connect to J-Link|Connecting to J-Link[^\n]*FAILED|No J-Link found|Connecting to J-Link failed/i],
        ['no-target', /Could not connect to target|Cannot connect to target|Target connection failed|Failed to attach to CPU|VTref[^\n]*0\.0\d*V|Target voltage:\s*0\.0/i],
        ['failed', /ERROR|Failed|verify failed|Verify failed/],
    ];
    for (const [code, pattern] of checks) {
        const line = find(pattern);
        if (line) {
            return { code, line };
        }
    }
    return { code: 'other', line: lines[lines.length - 1] ?? '' };
}

/** Output that means the tool will not go on (Commander waits for a device name then) */
const FATAL = /is unknown to this software version|No valid device has been selected|Failed to get index for device name/i;

export function getVersion(tools: JLinkTools, timeoutMs = 15000): Promise<string | undefined> {
    // Commander prints its banner and ends: the GDB server would wait for a probe
    const script = writeScript(['exit']);
    return new Promise(resolve => {
        execFile(tools.commander, [...(tools.commanderPrefix ?? []), '-NoGui', '1', '-CommandFile', script.file],
            { timeout: timeoutMs, windowsHide: true },
            (_error, stdout, stderr) => {
                script.remove();
                resolve(parseVersion(`${stdout}\n${stderr}`));
            });
    });
}

interface ServerPorts { gdb: number; swo: number; telnet: number; rtt: number }

/** The GDB server's arguments: SWD, this probe, local only, ends with the GDB connection, does not halt or touch registers */
export function gdbServerArgs(o: JLinkOptions, ports: ServerPorts): string[] {
    const args = ['-nogui', '-singlerun', '-noir', '-nohalt', '-LocalhostOnly', '1', '-if', 'SWD', '-device', o.device,
        '-speed', String(Math.max(1, Math.round(o.speed))),
        '-port', String(ports.gdb), '-swoport', String(ports.swo), '-telnetport', String(ports.telnet), '-RTTTelnetPort', String(ports.rtt)];
    if (o.serial) {
        args.push('-select', `USB=${o.serial}`);
    }
    return args;
}

/** Commander's arguments before the script */
export function commanderArgs(o: JLinkOptions): string[] {
    const args = ['-NoGui', '1', '-ExitOnError', '1', '-AutoConnect', '1', '-If', 'SWD', '-Device', o.device,
        '-Speed', String(Math.max(1, Math.round(o.speed)))];
    if (o.serial) {
        args.push('-USB', o.serial);
    }
    return args;
}

/** Commander wants paths with forward slashes, quoted */
export function scriptPath(file: string): string {
    return `"${file.replace(/\\/g, '/')}"`;
}

function writeScript(lines: string[]): { file: string; remove: () => void } {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'gdbesp32-jlink-'));
    const file = path.join(dir, 'commands.jlink');
    fs.writeFileSync(file, lines.join('\n') + '\n');
    return { file, remove: () => fs.rmSync(dir, { recursive: true, force: true }) };
}

export interface JLinkServer {
    port: number;
    output(): string;
    stop(): Promise<void>;
}

/** Runs a tool until it exits, or kills it on fatal output or the timeout */
function run(file: string, args: string[], timeoutMs: number, onOutput?: (text: string) => void): Promise<{ output: string; code: number | null; fatal: boolean; timedOut: boolean }> {
    return new Promise((resolve, reject) => {
        const child = spawn(file, args, { windowsHide: true, stdio: ['ignore', 'pipe', 'pipe'] });
        let output = '';
        let fatal = false;
        let timedOut = false;
        const timer = setTimeout(() => {
            timedOut = true;
            child.kill();
        }, timeoutMs);
        const onData = (chunk: Buffer) => {
            const text = chunk.toString();
            output += text;
            onOutput?.(text);
            if (!fatal && FATAL.test(output)) {
                fatal = true;
                child.kill();
            }
        };
        child.stdout!.on('data', onData);
        child.stderr!.on('data', onData);
        child.once('error', error => {
            clearTimeout(timer);
            reject(new JLinkError(`cannot run ${file}: ${error.message}`, output));
        });
        child.once('close', code => {
            clearTimeout(timer);
            resolve({ output, code, fatal, timedOut });
        });
    });
}

/**
 * Runs Commander with these commands (connecting first, ending with "exit").
 * Rejects with JLinkError when a command fails (-ExitOnError) or the device is unknown.
 */
export async function runCommander(tools: JLinkTools, o: JLinkOptions, commands: string[],
    options: { timeoutMs?: number; onOutput?: (text: string) => void } = {}): Promise<string> {
    const script = writeScript([...commands, 'exit']);
    try {
        const timeoutMs = options.timeoutMs ?? 60000;
        const result = await run(tools.commander, [...(tools.commanderPrefix ?? []), ...commanderArgs(o), '-CommandFile', script.file],
            timeoutMs, options.onOutput);
        // Killed at the timeout: its exit code is null, its last line just what it was doing
        if (result.timedOut && !result.fatal) {
            throw new JLinkError(`J-Link Commander did not finish in ${timeoutMs / 1000} s`, result.output);
        }
        if (result.fatal || result.code !== 0) {
            throw new JLinkError(diagnose(result.output).line || `J-Link Commander exited with ${result.code}`, result.output);
        }
        return result.output;
    } finally {
        script.remove();
    }
}

/**
 * Starts the GDB server on a free local port and waits until it waits for
 * GDB (it has connected to the probe and the target by then). It ends by
 * itself when the GDB connection closes (-singlerun).
 */
export async function startGdbServer(tools: JLinkTools, o: JLinkOptions,
    options: { timeoutMs?: number; onOutput?: (text: string) => void } = {}): Promise<JLinkServer> {
    const ports = { gdb: await freePort(), swo: await freePort(), telnet: await freePort(), rtt: await freePort() };
    const child: ChildProcess = spawn(tools.gdbServer, [...(tools.gdbServerPrefix ?? []), ...gdbServerArgs(o, ports)],
        { windowsHide: true, stdio: ['ignore', 'pipe', 'pipe'] });
    let output = '';
    let exited = false;
    // Exited, or never started (spawn failed: "error" without "exit"; stop() would wait forever)
    const exitPromise = new Promise<void>(resolve => {
        const done = () => {
            exited = true;
            resolve();
        };
        child.once('exit', done);
        child.once('error', done);
    });
    const onData = (chunk: Buffer) => {
        const text = chunk.toString();
        output += text;
        options.onOutput?.(text);
    };
    child.stdout!.on('data', onData);
    child.stderr!.on('data', onData);
    const stop = async () => {
        if (exited) {
            return;
        }
        child.kill();
        const timer = setTimeout(() => child.kill('SIGKILL'), 3000);
        await exitPromise;
        clearTimeout(timer);
    };
    try {
        await new Promise<void>((resolve, reject) => {
            const timeoutMs = options.timeoutMs ?? 20000;
            const timer = setTimeout(() => reject(new JLinkError(`the J-Link GDB Server did not start in ${timeoutMs / 1000} s`, output)), timeoutMs);
            const check = () => {
                if (/Waiting for GDB connection/.test(output)) {
                    clearTimeout(timer);
                    resolve();
                }
            };
            child.stdout!.on('data', check);
            child.stderr!.on('data', check);
            child.once('error', error => {
                clearTimeout(timer);
                reject(new JLinkError(`cannot run ${tools.gdbServer}: ${error.message}`, output));
            });
            void exitPromise.then(() => {
                clearTimeout(timer);
                reject(new JLinkError(diagnose(output).line || 'the J-Link GDB Server exited', output));
            });
        });
    } catch (error) {
        await stop();
        throw error;
    }
    return { port: ports.gdb, output: () => output, stop };
}

export interface JLinkDevice {
    vendor: string;
    name: string;
    core: string;
    flashStart?: number;
    flashSize?: number;
}

/**
 * Commander's ExpDevList CSV: "Manufacturer", "Device", "Core", {Flash areas}, {RAM areas}.
 * Flash areas are one {start, size} or several { {start, size}, ... }: the first is the main flash.
 */
export function parseDeviceList(csv: string): JLinkDevice[] {
    const out: JLinkDevice[] = [];
    for (const line of csv.split(/\r?\n/)) {
        const m = /^\s*"([^"]*)",\s*"([^"]*)",\s*"([^"]*)",\s*(.*)$/.exec(line);
        if (!m || m[2] === 'Device') {
            continue;
        }
        const device: JLinkDevice = { vendor: m[1], name: m[2], core: m[3] };
        const flash = /\{\s*(?:\{\s*)?0x([0-9a-fA-F]+),\s*0x([0-9a-fA-F]+)/.exec(m[4]);
        if (flash && parseInt(flash[2], 16) > 0) {
            device.flashStart = parseInt(flash[1], 16);
            device.flashSize = parseInt(flash[2], 16);
        }
        out.push(device);
    }
    return out;
}

/** J-Link's device list (Cortex-M only: what the debugger is for) */
export async function exportDeviceList(tools: JLinkTools): Promise<JLinkDevice[]> {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'gdbesp32-jlink-'));
    const csv = path.join(dir, 'devices.csv');
    const script = writeScript([`ExpDevList ${scriptPath(csv)}`, 'exit']);
    try {
        const result = await run(tools.commander, [...(tools.commanderPrefix ?? []), '-NoGui', '1', '-CommandFile', script.file], 60000);
        if (!fs.existsSync(csv)) {
            throw new JLinkError('J-Link Commander did not export its device list', result.output);
        }
        return parseDeviceList(fs.readFileSync(csv, 'utf8')).filter(d => /^Cortex-M/i.test(d.core));
    } finally {
        script.remove();
        fs.rmSync(dir, { recursive: true, force: true });
    }
}

/** A J-Link plugged in by USB, as Commander's ShowEmuList tells */
export interface JLinkProbe {
    serial: string;
    product: string;
}

/** "J-Link[0]: Connection: USB, Serial number: 678839261, ProductName: J-Link-OB-STM32F072, Nickname: <not set>" */
export function parseEmuList(output: string): JLinkProbe[] {
    const probes: JLinkProbe[] = [];
    for (const m of output.matchAll(/J-Link\[\d+\]:\s*Connection:\s*USB,\s*Serial number:\s*(\d+),\s*ProductName:\s*([^,\r\n]+)/g)) {
        probes.push({ serial: m[1], product: m[2].trim() });
    }
    return probes;
}

/** The J-Links plugged in (Commander only looks at USB: no target, no device needed) */
export async function listProbes(tools: JLinkTools): Promise<JLinkProbe[]> {
    const script = writeScript(['ShowEmuList USB', 'exit']);
    try {
        const result = await run(tools.commander, [...(tools.commanderPrefix ?? []), '-NoGui', '1', '-CommandFile', script.file], 20000);
        if (result.timedOut) {
            throw new JLinkError('J-Link Commander did not list the J-Links in 20 s', result.output);
        }
        return parseEmuList(result.output);
    } finally {
        script.remove();
    }
}

/** A name prefix to look for, from a flash driver name the network status gave ("STM32F4" -> "STM32F4") */
export function suggestPrefix(flashDriver: string | undefined): string | undefined {
    return /^(STM32[A-Z]\d|GD32[A-Z]\d+)/i.exec(flashDriver ?? '')?.[1]?.toUpperCase();
}

/**
 * Commander's commands to reset: running, or halted. J-Link lets the core run
 * again on closing when it was running at connecting, unless told not to.
 */
export function resetCommands(halt: boolean): string[] {
    return halt ? ['exec SetRestartOnClose = 0', 'r', 'h'] : ['r', 'g'];
}

/**
 * Commander's commands to program files and check them: halt, program the
 * HEX (the whole image), compare each segment's .bin, then run from reset
 */
export function flashCommands(hexFile: string, bins: Array<{ file: string; addr: number }>): string[] {
    return ['r', 'h', `loadfile ${scriptPath(hexFile)}`,
        ...bins.map(b => `verifybin ${scriptPath(b.file)}, 0x${b.addr.toString(16).toUpperCase().padStart(8, '0')}`),
        'r', 'g'];
}
