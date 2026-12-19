/**
 * The debugger as a USB CMSIS-DAP v2 probe (ESP32-S2 / S3 / S31): OpenOCD on
 * this computer is the GDB server then. The adapter options are those of
 * tools/skill/scripts/gdbs.py (usb-server). Flashing goes through OpenOCD's
 * GDB port with the same code as over the network (core/flash.ts): OpenOCD
 * serves the memory map, vFlash and qCRC too.
 */
import { ChildProcess, execFile, spawn } from 'child_process';
import { freePort } from './net';

export interface UsbOptions {
    target: string;        // OpenOCD target config: "target/stm32f4x.cfg", or a file
    speed: number;         // kHz
    speedSet?: boolean;    // The user chose it (gdbEsp32.usb.speed): it wins over the target config's
    vidpid?: string;       // "303a:4010": only this probe (the firmware's default)
    serial?: string;       // USB serial number, when several are plugged in
    cputapid?: string;     // CPUTAPID override, for compatible chips (UNEXPECTED idcode)
}

/** How OpenOCD is run: its path, and arguments before ours (tests run a fake through Python) */
export interface OpenOcdCommand {
    path: string;
    prefixArgs?: string[];
}

export const DEFAULT_VIDPID = '303a:4010';

/** Tcl of a "vid:pid" pair, or undefined when it is not one */
function vidPid(text: string): string | undefined {
    const m = /^\s*(?:0x)?([0-9a-f]{1,4})\s*:\s*(?:0x)?([0-9a-f]{1,4})\s*$/i.exec(text);
    return m ? `0x${m[1].toLowerCase()} 0x${m[2].toLowerCase()}` : undefined;
}

/**
 * Commands before the target config: the CMSIS-DAP interface over USB bulk,
 * which probe, SWD and its clock. Newer OpenOCD names some commands
 * differently: each is tried in turn.
 */
export function adapterCommands(o: UsbOptions): string[] {
    const out = ['source [find interface/cmsis-dap.cfg]', 'catch {cmsis-dap backend usb_bulk}'];
    const vp = o.vidpid ? vidPid(o.vidpid) : undefined;
    if (vp) {
        out.push(`if {[catch {adapter usb vid_pid ${vp}}]} {if {[catch {cmsis-dap vid_pid ${vp}}]} {cmsis_dap_vid_pid ${vp}}}`);
    }
    if (o.serial) {
        out.push(`adapter serial ${tclWord(o.serial)}`);
    }
    out.push('transport select swd', `adapter speed ${Math.max(1, Math.round(o.speed))}`);
    if (o.cputapid) {
        out.push(`set CPUTAPID ${tclWord(o.cputapid)}`);
    }
    return out;
}

/** A word Tcl takes as it is */
function tclWord(text: string): string {
    return /^[\w.:\-/]+$/.test(text) ? text : `{${text.replace(/[{}]/g, '')}}`;
}

/** OpenOCD wants forward slashes, also on Windows */
export function targetFile(target: string): string {
    return target.replace(/\\/g, '/');
}

/** After the target config: GDB detaching lets the target run (as the network GDB server does) */
export const DETACH_RESUMES = '[target current] configure -event gdb-detach { catch resume }';

/**
 * The servers' ports as -c options: the GDB port (a number or "disabled"),
 * Tcl and telnet off. "gdb port" is newer than the 0.12.0 release (which has
 * only gdb_port, and newer ones call gdb_port deprecated): the new name, else the old.
 */
export function serverPorts(gdb: string): string[] {
    const set = (name: string, value: string) => `if {[catch {${name} port ${value}}]} {${name}_port ${value}}`;
    return ['-c', set('gdb', gdb), '-c', set('tcl', 'disabled'), '-c', set('telnet', 'disabled')];
}

/** "0.12.0" from "Open On-Chip Debugger 0.12.0+dev-01234 (2024-...)"; undefined if none */
export function parseVersion(text: string): string | undefined {
    return /Open On-Chip Debugger\s+v?(\d+\.\d+\.\d+)/.exec(text)?.[1];
}

/** The skill's minimum: 0.12 has read_memory / write_memory and "adapter serial" */
export function versionOk(version: string): boolean {
    const [major, minor] = version.split('.').map(Number);
    return major > 0 || minor >= 12;
}

export function getVersion(command: OpenOcdCommand): Promise<string | undefined> {
    return new Promise(resolve => {
        execFile(command.path, [...(command.prefixArgs ?? []), '--version'], { timeout: 10000, windowsHide: true },
            (_error, stdout, stderr) => resolve(parseVersion(`${stdout}\n${stderr}`)));
    });
}

export class OpenOcdError extends Error {
    constructor(message: string, readonly output: string) {
        super(message);
        this.name = 'OpenOcdError';
    }
}

/** What went wrong, from OpenOCD's output: a reason code and its own error line */
export function diagnose(output: string): { code: 'no-probe' | 'busy' | 'no-target' | 'no-config' | 'other'; line: string } {
    const errors = output.split(/\r?\n/).filter(l => /^Error:/.test(l.trim()));
    const line = errors[errors.length - 1]?.trim() ?? output.trim().split(/\r?\n/).pop() ?? '';
    if (/unable to find a matching CMSIS-DAP device|No CMSIS-DAP device found|unable to open CMSIS-DAP device/i.test(output)) {
        return { code: /LIBUSB_ERROR_ACCESS|LIBUSB_ERROR_BUSY|claim interface/i.test(output) ? 'busy' : 'no-probe', line };
    }
    if (/LIBUSB_ERROR_ACCESS|LIBUSB_ERROR_BUSY|claim interface/i.test(output)) {
        return { code: 'busy', line };
    }
    if (/couldn't open .*\.cfg|Can't find .*\.cfg/i.test(output)) {
        return { code: 'no-config', line };
    }
    if (/UNEXPECTED idcode|Invalid ACK|Error connecting DP|Could not initialize the debug port|examination failed|DAP transaction stalled/i.test(output)) {
        return { code: 'no-target', line };
    }
    return { code: 'other', line };
}

export interface OpenOcdServer {
    port: number;
    /** Everything OpenOCD wrote so far */
    output(): string;
    /** Ends OpenOCD (gracefully when it listens to "shutdown", else killed) */
    stop(): Promise<void>;
}

/**
 * Starts OpenOCD as a GDB server on a free local port and waits until it
 * listens. Rejects with OpenOcdError (and OpenOCD's output) when it exits first.
 */
export async function startGdbServer(command: OpenOcdCommand, o: UsbOptions, options: { timeoutMs?: number; onOutput?: (text: string) => void } = {}): Promise<OpenOcdServer> {
    const port = await freePort();
    const args = [...(command.prefixArgs ?? [])];
    for (const c of adapterCommands(o)) {
        args.push('-c', c);
    }
    args.push('-f', targetFile(o.target));
    for (const c of afterTargetCommands(o)) {
        args.push('-c', c);
    }
    args.push('-c', 'bindto 127.0.0.1', ...serverPorts(String(port)));
    const child: ChildProcess = spawn(command.path, args, { windowsHide: true, stdio: ['ignore', 'pipe', 'pipe'] });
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
            const timer = setTimeout(() => reject(new OpenOcdError(`OpenOCD did not start in ${timeoutMs / 1000} s`, output)), timeoutMs);
            const check = () => {
                if (new RegExp(`Listening on port ${port} for gdb connections`).test(output)) {
                    clearTimeout(timer);
                    resolve();
                }
            };
            child.stdout!.on('data', check);
            child.stderr!.on('data', check);
            child.once('error', error => {
                clearTimeout(timer);
                reject(new OpenOcdError(`cannot run ${command.path}: ${error.message}`, output));
            });
            void exitPromise.then(() => {
                clearTimeout(timer);
                reject(new OpenOcdError(diagnose(output).line || 'OpenOCD exited', output));
            });
        });
    } catch (error) {
        await stop();
        throw error;
    }
    return { port, output: () => output, stop };
}

/**
 * Commands after the target config: the clock the user chose, again. Stock
 * configs set their own (stm32f1x 1000 kHz) and raise it in reset-init
 * (stm32f4x 8000 kHz, run before flashing): it comes last there too, after
 * what the config does (its PLL setup stays). Without a clock of the user's:
 * none, the config's speeds hold (chosen for the chip's clock after reset).
 */
export function afterTargetCommands(o: UsbOptions): string[] {
    if (!o.speedSet) {
        return [];
    }
    const speed = `adapter speed ${Math.max(1, Math.round(o.speed))}`;
    return [speed, `set _gdbesp32_t [target current]; $_gdbesp32_t configure -event reset-init "[$_gdbesp32_t cget -event reset-init]\n${speed}"`];
}

/** Runs OpenOCD for some commands after init ("reset run"), then lets it exit */
export function runCommands(command: OpenOcdCommand, o: UsbOptions, commands: string[], timeoutMs = 30000): Promise<string> {
    const args = [...(command.prefixArgs ?? [])];
    for (const c of adapterCommands(o)) {
        args.push('-c', c);
    }
    args.push('-f', targetFile(o.target));
    for (const c of afterTargetCommands(o)) {
        args.push('-c', c);
    }
    args.push(...serverPorts('disabled'), '-c', 'init');
    for (const c of commands) {
        args.push('-c', c);
    }
    args.push('-c', 'shutdown');
    return new Promise((resolve, reject) => {
        execFile(command.path, args, { timeout: timeoutMs, windowsHide: true }, (error, stdout, stderr) => {
            const output = `${stdout}\n${stderr}`;
            if (error) {
                reject(new OpenOcdError(diagnose(output).line || error.message, output));
            } else {
                resolve(output);
            }
        });
    });
}

/** What OpenOCD says of the probe it opened: "Info : CMSIS-DAP: Serial# = ...", "... FW Version = ..." */
export function parseProbeInfo(output: string): { found: boolean; serial?: string; firmware?: string } {
    const serial = /CMSIS-DAP: Serial# = (\S+)/.exec(output)?.[1];
    const firmware = /CMSIS-DAP: FW Version = (\S+)/.exec(output)?.[1];
    return { found: Boolean(serial || firmware) || /CMSIS-DAP: Interface (?:ready|Initialised)/.test(output), serial, firmware };
}

/**
 * Looks for the probe only: OpenOCD opens it (with the adapter options) and
 * ends, with no target config, so the chip is not touched. Rejects with
 * OpenOcdError when it is not there or cannot be opened.
 */
export function findProbe(command: OpenOcdCommand, o: Omit<UsbOptions, 'target'>, timeoutMs = 15000): Promise<{ serial?: string; firmware?: string }> {
    const args = [...(command.prefixArgs ?? [])];
    for (const c of adapterCommands({ ...o, target: '' })) {
        args.push('-c', c);
    }
    args.push(...serverPorts('disabled'), '-c', 'init', '-c', 'shutdown');
    return new Promise((resolve, reject) => {
        execFile(command.path, args, { timeout: timeoutMs, windowsHide: true }, (error, stdout, stderr) => {
            const output = `${stdout}\n${stderr}`;
            const info = parseProbeInfo(output);
            // Opened is enough: without a target OpenOCD may still complain afterwards
            if (info.found) {
                resolve({ serial: info.serial, firmware: info.firmware });
            } else {
                reject(new OpenOcdError(diagnose(output).line || error?.message || 'OpenOCD did not open the probe', output));
            }
        });
    });
}

/** Families of the debugger's built-in flash drivers -> OpenOCD target configs */
const FAMILY_TARGETS: Record<string, string> = {
    STM32F0: 'target/stm32f0x.cfg', STM32F1: 'target/stm32f1x.cfg', STM32F2: 'target/stm32f2x.cfg',
    STM32F3: 'target/stm32f3x.cfg', STM32F4: 'target/stm32f4x.cfg', STM32F7: 'target/stm32f7x.cfg',
    STM32L4: 'target/stm32l4x.cfg', STM32G0: 'target/stm32g0x.cfg', STM32G4: 'target/stm32g4x.cfg',
    STM32C0: 'target/stm32c0x.cfg',
};

/** A target config for a flash driver name the network status gave ("STM32F4"), if known */
export function targetForFlashDriver(name: string | undefined): string | undefined {
    const family = /^(STM32[A-Z]\d)/i.exec(name ?? '')?.[1]?.toUpperCase();
    return family ? FAMILY_TARGETS[family] : undefined;
}
