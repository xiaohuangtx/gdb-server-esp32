/**
 * Debugging goes through Cortex-Debug: a "gdb-esp32" configuration becomes a
 * cortex-debug one, aimed at the debugger's GDB server over the network
 * (servertype external), at OpenOCD with the debugger as its USB probe
 * (servertype openocd), or at SEGGER's GDB server with a J-Link (servertype
 * jlink). Plain cortex-debug configurations aimed at a ".local"
 * name get the address resolved here (Windows may resolve it slowly or not at all).
 */
import * as crypto from 'crypto';
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import * as vscode from 'vscode';
import { elfHasSymbol, elfLoadSegments, gdbLoadMisses, toIntelHex } from './core/image';
import { isLocalName } from './core/mdns';
import { DETACH_RESUMES, adapterCommands, afterTargetCommands, targetFile } from './core/openocd';
import { JLINK_RESET } from './core/jlink';
import { DEFAULT_GDB_PORT, Device, DeviceManager, Transport, deviceKey, isLocalProbe, parseDeviceRef } from './device';
import {
    DebugFiles, PICK_KEY, dynamicConfigurations, newConfiguration, newName, pickDebugFiles, pickLoadFile, saveConfiguration, savedFor, withFiles,
} from './debugFiles';
import { hasVariables, substitute } from './firmware';
import { pickDevice } from './picker';
import { JLinkSupport } from './jlink';
import { Terminals } from './terminals';
import { UsbSupport } from './usb';
import { config, errorMessage, t } from './util';

/** Our mark on a session's configuration: which debugger it uses, how */
export interface SessionMark {
    transport: Transport;
    host: string;
    port: number;
    address: string;
    /** USB / J-Link: name of Cortex-Debug's RTT terminal, when we turned RTT on */
    rttTerminal?: string;
}

/** On a session's configuration: the hex to make each time it starts (after its preLaunchTask) */
interface LoadHexJob {
    elf: string;
    hex: string;
}

const OWN_KEYS = ['device', 'load', 'loadFile', 'openRtt'];

/**
 * A session resolved for a probe here holds it until its debug adapter is
 * created: this long after it, or after the last task it waits for (its
 * preLaunchTask) ended; never longer than START_MAX_MS
 */
const START_GRACE_MS = 15000;
const START_MAX_MS = 10 * 60 * 1000;

/** Label of Cortex-Debug's RTT terminal over USB (its name, "-1"… added when taken) */
const USB_RTT_LABEL = 'RTT · USB';
const JLINK_RTT_LABEL = 'RTT · J-Link';

/** GDB's commands to reset and halt: OpenOCD's and the debugger's in one, J-Link's in two */
const RESET_HALT = ['monitor reset halt'];
const JLINK_RESET_HALT = JLINK_RESET.resetHalt.map(c => `monitor ${c}`);
/** GDB reads the registers again (after a monitor command reset the core) */
const FLUSH_REGISTERS = 'maintenance flush register-cache';

/**
 * Where the hex of an ELF's load image goes (one per ELF): the temp
 * directory (the system clears it), one per user (Linux's /tmp is shared:
 * another user's directory cannot be written)
 */
function loadHexPath(executable: string): string {
    const user = process.getuid?.() ?? os.userInfo().username;
    const hexDir = path.join(os.tmpdir(), `gdb-esp32-${user}`);
    const tag = crypto.createHash('sha1').update(path.resolve(executable)).digest('hex').slice(0, 8);
    return path.join(hexDir, `${path.basename(executable, path.extname(executable))}-${tag}.hex`);
}

/** Writes the hex of an ELF's load image (throws when the ELF cannot be read) */
export function writeLoadHex(elf: string, hex: string): void {
    const data = fs.readFileSync(elf);
    fs.mkdirSync(path.dirname(hex), { recursive: true });
    fs.writeFileSync(hex, toIntelHex(elfLoadSegments(data, path.basename(elf))));
}

/**
 * The file GDB loads: the loadFile when set; for an ELF that GDB would load
 * wrongly (Keil's .axf, see gdbLoadMisses) a hex of its load image; else
 * none (GDB loads the executable). elf: the hex is made (again) from it when
 * the session starts: the preLaunchTask builds it after this, and restarting
 * to flash again starts the resolved configuration, without coming here.
 */
export function loadFileFor(cfg: vscode.DebugConfiguration, folder: vscode.WorkspaceFolder | undefined): { file: string; elf?: string } | undefined {
    if (typeof cfg.loadFile === 'string' && cfg.loadFile.trim()) {
        return { file: substitute(cfg.loadFile.trim(), folder) };
    }
    if (typeof cfg.executable !== 'string') {
        return undefined;
    }
    const executable = substitute(cfg.executable, folder);
    if (hasVariables(executable)) {
        return undefined;  // ${command:…} and the like: not known here
    }
    const builtLater = typeof cfg.preLaunchTask === 'string' && cfg.preLaunchTask.trim() !== '';
    let data: Buffer | undefined;
    try {
        data = fs.readFileSync(executable);
    } catch {
        // Not built yet
    }
    // Not built yet but a preLaunchTask builds it: Keil's output is an .axf
    if (!(data ? gdbLoadMisses(data) : builtLater && /\.axf$/i.test(executable))) {
        return undefined;
    }
    const hex = loadHexPath(executable);
    // The last build's hex must not be loaded if making the new one fails
    fs.rmSync(hex, { force: true });
    if (builtLater) {
        return { file: hex, elf: executable };
    }
    try {
        writeLoadHex(executable, hex);
    } catch (error) {
        // GDB then finds no file to load: better than "load" of the .axf (initial values in RAM, a HardFault)
        void vscode.window.showErrorMessage(t('Cannot make the image to load from {0}: {1}', path.basename(executable), errorMessage(error)));
        return { file: hex };  // Said once, not again when the session starts
    }
    return { file: hex, elf: executable };
}

/**
 * GDB's commands to start a launch session (unless the configuration has
 * its own): reset and halt, program (the executable, the loadFile or the
 * hex of a Keil .axf), then reset and halt again: "load" sets the PC to the
 * ELF's entry (Keil: __main, past Reset_Handler and SystemInit, the FPU
 * still off), a reset starts as the chip does. GDB does not know a monitor
 * command reset the core: it reads the registers again (else it shows the
 * PC "load" set).
 */
export function setLaunchCommands(out: vscode.DebugConfiguration, cfg: vscode.DebugConfiguration, folder: vscode.WorkspaceFolder | undefined,
    resetHalt = RESET_HALT): void {
    if (out.overrideLaunchCommands !== undefined) {
        return;
    }
    if (cfg.load === false) {
        out.overrideLaunchCommands = [...resetHalt];
        return;
    }
    const load = loadFileFor(cfg, folder);
    if (load?.elf) {
        out.gdbEsp32LoadHex = { elf: load.elf, hex: load.file } as LoadHexJob;
    }
    // Forward slashes and quotes: GDB splits the argument like a shell (backslash escapes)
    out.overrideLaunchCommands = [...resetHalt, load ? `load "${load.file.replace(/\\/g, '/')}"` : 'load', ...resetHalt, FLUSH_REGISTERS];
}

/** The hex of a Keil .axf as it is now: its preLaunchTask or the user built it meanwhile (see loadFileFor) */
function makeLoadHex(session: vscode.DebugSession): void {
    const job = session.configuration.gdbEsp32LoadHex as LoadHexJob | undefined;
    if (!job || typeof job.elf !== 'string' || typeof job.hex !== 'string') {
        return;
    }
    try {
        // The last build's must not be loaded if making the new one fails
        fs.rmSync(job.hex, { force: true });
        writeLoadHex(job.elf, job.hex);
    } catch (error) {
        void vscode.window.showErrorMessage(t('Cannot make the image to load from {0}: {1}', path.basename(job.elf), errorMessage(error)));
    }
}

/** Whether a session's launch commands program the target */
export function sessionLoads(configuration: vscode.DebugConfiguration): boolean {
    const commands = configuration.overrideLaunchCommands;
    return configuration.request !== 'attach' && Array.isArray(commands) && commands.some(c => typeof c === 'string' && /^load(\s|$)/.test(c));
}

/**
 * Cortex-Debug's RTT (over OpenOCD or J-Link) when the firmware has the
 * control block and RTT is wanted: sets out.rttConfig, returns the terminal's
 * label. Not built yet, a preLaunchTask builds it (after this): on, and
 * Cortex-Debug looks for the control block in the built ELF (without one it
 * turns RTT off, a line in the debug console).
 */
function cortexRtt(folder: vscode.WorkspaceFolder | undefined, cfg: vscode.DebugConfiguration, out: vscode.DebugConfiguration, label: string): string | undefined {
    const open = typeof cfg.openRtt === 'boolean' ? cfg.openRtt : config(folder).get<boolean>('rtt.openOnDebug', true);
    if (out.rttConfig !== undefined || !open || typeof cfg.executable !== 'string') {
        return undefined;
    }
    const executable = substitute(cfg.executable, folder);
    let data: Buffer | undefined;
    try {
        data = fs.readFileSync(executable);
    } catch {
        // Not built yet
    }
    const builtLater = typeof cfg.preLaunchTask === 'string' && cfg.preLaunchTask.trim() !== '';
    if (data ? elfHasSymbol(data, '_SEGGER_RTT') : builtLater && !hasVariables(executable)) {
        out.rttConfig = { enabled: true, address: 'auto', decoders: [{ label, port: 0, type: 'console' }] };
        return label;
    }
    return undefined;
}

export class DebugSupport implements vscode.Disposable {
    private readonly sessions = new Map<string, vscode.DebugSession>();
    /** Sessions that opened our RTT terminal: the key of its debugger */
    private readonly rttOpened = new Map<string, string>();
    private readonly disposables: vscode.Disposable[] = [];
    /**
     * USB / J-Link sessions resolved, their debug adapter not created yet
     * (the preLaunchTask runs): a second F5 meanwhile would start a second
     * GDB server that cannot open the probe
     */
    private readonly starting = new Map<'usb' | 'jlink', { until: number; max: number }>();
    /** Tasks started while one is resolved (its preLaunchTask, most likely; background ones never end, not counted) */
    private readonly startingTasks = new Set<vscode.TaskExecution>();
    /** USB / J-Link sessions from their debug adapter's creation to their end (a failed launch ends too): they hold the probe */
    private readonly adapters = new Map<string, 'usb' | 'jlink'>();

    constructor(private readonly manager: DeviceManager, private readonly terminals: Terminals, private readonly usb: UsbSupport,
        private readonly jlink: JLinkSupport) {
        this.disposables.push(
            vscode.debug.registerDebugConfigurationProvider('gdb-esp32', {
                // A new launch.json: the files picked from the project, no placeholder to edit
                provideDebugConfigurations: async folder => {
                    const files = await pickDebugFiles(folder);
                    return files ? [newConfiguration(files)] : [];
                },
                resolveDebugConfiguration: (folder, cfg, token) => this.resolve(folder, cfg, token),
            }),
            // "GDB-ESP32…" in the Run and Debug list: the project's ELF / AXF files to start from
            vscode.debug.registerDebugConfigurationProvider('gdb-esp32', {
                provideDebugConfigurations: folder => dynamicConfigurations(folder),
            }, vscode.DebugConfigurationProviderTriggerKind.Dynamic),
            vscode.debug.registerDebugConfigurationProvider('cortex-debug', {
                resolveDebugConfiguration: (_folder, cfg) => this.resolveCortexDebug(cfg),
            }),
            // Created when the session starts, after its preLaunchTask built the ELF, before GDB loads
            vscode.debug.registerDebugAdapterTrackerFactory('cortex-debug', {
                createDebugAdapterTracker: session => {
                    makeLoadHex(session);
                    // From now on the session holds the probe (until it ends, launched or not)
                    const transport = (session.configuration.gdbEsp32 as SessionMark | undefined)?.transport;
                    if (transport === 'usb' || transport === 'jlink') {
                        this.adapters.set(session.id, transport);
                        this.starting.delete(transport);
                    }
                    return undefined;
                },
            }),
            vscode.debug.onDidStartDebugSession(session => this.onStart(session)),
            // A preLaunchTask: the reservation lasts while it runs, then the session starts or never does (the build failed)
            vscode.tasks.onDidStartTask(e => {
                if (this.starting.size && !e.execution.task.isBackground) {
                    this.startingTasks.add(e.execution);
                }
            }),
            vscode.tasks.onDidEndTask(e => {
                if (this.startingTasks.delete(e.execution)) {
                    for (const reservation of this.starting.values()) {
                        reservation.until = Date.now() + START_GRACE_MS;
                    }
                }
            }),
            vscode.debug.onDidTerminateDebugSession(session => {
                this.adapters.delete(session.id);
                if (this.sessions.delete(session.id)) {
                    const mark = session.configuration.gdbEsp32 as SessionMark;
                    this.closeRtt(session, mark);
                    const device = this.manager.current;
                    if (device && deviceKey(mark.host) === device.key) {
                        // GDB let go of the target: it runs again
                        setTimeout(() => void this.manager.refreshStatus(device).catch(() => undefined), 500);
                    }
                }
            }),
        );
    }

    dispose(): void {
        this.disposables.forEach(d => d.dispose());
    }

    /** The session's RTT terminal goes with it (gdbEsp32.rtt.closeOnDebugStop) */
    private closeRtt(session: vscode.DebugSession, mark: SessionMark): void {
        const key = this.rttOpened.get(session.id);
        this.rttOpened.delete(session.id);
        if (!config(session.workspaceFolder).get<boolean>('rtt.closeOnDebugStop', true)) {
            return;
        }
        if (key) {
            this.terminals.close('rtt', key);
        }
        const name = mark.rttTerminal;
        if (name) {
            // Cortex-Debug's: it keeps them for the next session otherwise
            for (const terminal of vscode.window.terminals) {
                if (terminal.name === name || terminal.name.startsWith(name + '-')) {
                    terminal.dispose();
                }
            }
        }
    }

    /** Our running debug session on this debugger, if any */
    sessionFor(device: Device): vscode.DebugSession | undefined {
        for (const session of this.sessions.values()) {
            const mark = session.configuration.gdbEsp32 as SessionMark;
            if (isLocalProbe(mark.transport)) {
                continue;
            }
            if (deviceKey(mark.host) === device.key || (device.address && mark.address === device.address)) {
                return session;
            }
        }
        return undefined;
    }

    private onStart(session: vscode.DebugSession): void {
        const mark = session.configuration.gdbEsp32 as SessionMark | undefined;
        if (session.type !== 'cortex-debug' || !mark) {
            return;
        }
        this.sessions.set(session.id, session);
        if (isLocalProbe(mark.transport)) {
            return;  // RTT is Cortex-Debug's own over OpenOCD / J-Link
        }
        const open = session.configuration.gdbEsp32OpenRtt ?? config(session.workspaceFolder).get<boolean>('rtt.openOnDebug', true);
        if (open) {
            const current = this.manager.current;
            const device = current && current.key === deviceKey(mark.host) ? current : new Device(mark.host, mark.port);
            device.address ??= mark.address;
            this.terminals.show('rtt', device, true);
            this.rttOpened.set(session.id, device.key);
        }
    }

    private async resolve(folder: vscode.WorkspaceFolder | undefined, cfg: vscode.DebugConfiguration,
        token?: vscode.CancellationToken): Promise<vscode.DebugConfiguration | undefined | null> {
        if (!cfg.type && !cfg.request && !cfg.name) {
            // F5 without a launch.json: both files are picked
            const files = await pickDebugFiles(folder);
            if (!files) {
                return undefined;
            }
            cfg = await this.keep(folder, files);
        } else if (cfg[PICK_KEY] === 'loadFile' || cfg[PICK_KEY] === 'all') {
            // From the Run and Debug list: the rest is picked, unless launch.json has it already
            const saved = cfg[PICK_KEY] === 'loadFile' && folder && typeof cfg.executable === 'string' ? savedFor(folder, cfg.executable) : undefined;
            if (saved) {
                cfg = { ...saved };
            } else {
                let files: DebugFiles | undefined;
                if (cfg[PICK_KEY] === 'loadFile') {
                    const loadFile = await pickLoadFile(folder, cfg.executable);
                    files = loadFile === undefined ? undefined : loadFile ? { executable: cfg.executable, loadFile } : { executable: cfg.executable };
                } else {
                    files = await pickDebugFiles(folder);
                }
                if (!files) {
                    return undefined;
                }
                cfg = await this.keep(folder, files);
            }
            delete cfg[PICK_KEY];
        }
        const checked = await this.checkFiles(folder, cfg);
        if (!checked || token?.isCancellationRequested) {
            return undefined;
        }
        cfg = checked;
        const transport: Transport = cfg.transport === 'usb' || cfg.transport === 'network' || cfg.transport === 'jlink' ? cfg.transport
            : this.manager.transportIn(folder);
        if (transport === 'usb') {
            return this.resolveLocal('usb', folder, cfg, token);
        }
        if (transport === 'jlink') {
            return this.resolveLocal('jlink', folder, cfg, token);
        }
        let device: Device | undefined;
        if (typeof cfg.device === 'string' && cfg.device.trim()) {
            const ref = parseDeviceRef(cfg.device);
            if (!ref) {
                void vscode.window.showErrorMessage(t('"device" in the debug configuration is not a host name or address: {0}', cfg.device));
                return undefined;
            }
            device = await this.manager.use(ref, { remember: false });
        } else {
            device = await this.manager.ensureDevice(() => pickDevice(this.manager, { auto: true }));
        }
        if (!device || token?.isCancellationRequested) {
            return undefined;
        }
        if (!await this.checkFree(device)) {
            return undefined;
        }
        const address = await this.manager.gdbAddress(device);
        const out: vscode.DebugConfiguration = { ...cfg, type: 'cortex-debug', servertype: 'external', gdbTarget: address };
        for (const key of OWN_KEYS) {
            delete out[key];
        }
        out.cwd ??= folder?.uri.fsPath;
        if (cfg.request !== 'attach') {
            setLaunchCommands(out, cfg, folder);
        }
        out.overrideRestartCommands ??= ['monitor reset halt'];
        out.overrideResetCommands ??= ['monitor reset halt'];
        if (cfg.liveWatch === undefined || cfg.liveWatch === true) {
            // A second GDB connection: the debugger serves it as a watch connection
            out.liveWatch = { enabled: true, samplesPerSecond: 4 };
        } else if (cfg.liveWatch === false) {
            delete out.liveWatch;
        }
        out.gdbEsp32 = { transport: 'network', host: device.host, port: device.gdbPort, address: device.address } as SessionMark;
        if (typeof cfg.openRtt === 'boolean') {
            out.gdbEsp32OpenRtt = cfg.openRtt;
        }
        return out;
    }

    /**
     * Over USB: Cortex-Debug starts OpenOCD with the debugger as its CMSIS-DAP
     * probe (the options of gdbs.py usb-server) and shows RTT in its own
     * terminal when the firmware has it
     */
    private async resolveUsb(folder: vscode.WorkspaceFolder | undefined, cfg: vscode.DebugConfiguration): Promise<vscode.DebugConfiguration | undefined> {
        const command = await this.usb.ensureOpenOcd();
        if (!command) {
            return undefined;
        }
        const options = await this.usb.ensureOptions({ target: typeof cfg.openocdTarget === 'string' ? cfg.openocdTarget : undefined }, folder);
        if (!options) {
            return undefined;
        }
        const out: vscode.DebugConfiguration = { ...cfg, type: 'cortex-debug', servertype: 'openocd' };
        for (const key of [...OWN_KEYS, 'transport', 'openocdTarget', 'jlinkDevice']) {
            delete out[key];
        }
        out.cwd ??= folder?.uri.fsPath;
        if (!command.prefixArgs && !out.serverpath) {
            out.serverpath = command.path;
        }
        out.configFiles ??= [targetFile(options.target)];
        out.openOCDPreConfigLaunchCommands = [...adapterCommands(options), ...(cfg.openOCDPreConfigLaunchCommands ?? [])];
        // After the target config (Cortex-Debug's configFiles): the user's clock wins over the config's
        out.openOCDLaunchCommands = [...afterTargetCommands(options), DETACH_RESUMES, ...(cfg.openOCDLaunchCommands ?? [])];
        if (cfg.request !== 'attach') {
            setLaunchCommands(out, cfg, folder);
        }
        out.overrideRestartCommands ??= ['monitor reset halt'];
        out.overrideResetCommands ??= ['monitor reset halt'];
        if (cfg.liveWatch === undefined || cfg.liveWatch === true) {
            out.liveWatch = { enabled: true, samplesPerSecond: 4 };
        } else if (cfg.liveWatch === false) {
            delete out.liveWatch;
        }
        // RTT through OpenOCD when the firmware has the control block (Cortex-Debug finds its address)
        const rttTerminal = cortexRtt(folder, cfg, out, USB_RTT_LABEL);
        out.gdbEsp32 = { transport: 'usb', host: 'usb', port: 0, address: '', rttTerminal } as SessionMark;
        return out;
    }

    /**
     * With a J-Link: Cortex-Debug starts SEGGER's GDB server for the device
     * and shows RTT in its own terminal when the firmware has it
     */
    private async resolveJlink(folder: vscode.WorkspaceFolder | undefined, cfg: vscode.DebugConfiguration): Promise<vscode.DebugConfiguration | undefined> {
        const tools = await this.jlink.ensureTools();
        if (!tools) {
            return undefined;
        }
        const options = await this.jlink.ensureOptions({ device: typeof cfg.jlinkDevice === 'string' ? cfg.jlinkDevice : undefined }, folder);
        if (!options) {
            return undefined;
        }
        const out: vscode.DebugConfiguration = { ...cfg, type: 'cortex-debug', servertype: 'jlink' };
        // Our "device" is the network debugger: Cortex-Debug's is the chip
        for (const key of [...OWN_KEYS, 'transport', 'openocdTarget', 'jlinkDevice']) {
            delete out[key];
        }
        out.device = options.device;
        out.interface ??= 'swd';
        if (options.serial && out.serialNumber === undefined) {
            out.serialNumber = options.serial;
        }
        out.cwd ??= folder?.uri.fsPath;
        if (!tools.gdbServerPrefix && !out.serverpath) {
            out.serverpath = tools.gdbServer;
        }
        out.serverArgs = ['-speed', String(options.speed), ...(Array.isArray(cfg.serverArgs) ? cfg.serverArgs : [])];
        if (cfg.request !== 'attach') {
            setLaunchCommands(out, cfg, folder, JLINK_RESET_HALT);
        }
        out.overrideRestartCommands ??= [...JLINK_RESET_HALT];
        out.overrideResetCommands ??= [...JLINK_RESET_HALT];
        if (cfg.liveWatch === undefined || cfg.liveWatch === true) {
            out.liveWatch = { enabled: true, samplesPerSecond: 4 };
        } else if (cfg.liveWatch === false) {
            delete out.liveWatch;
        }
        // RTT through SEGGER's GDB server when the firmware has the control block
        const rttTerminal = cortexRtt(folder, cfg, out, JLINK_RTT_LABEL);
        out.gdbEsp32 = { transport: 'jlink', host: 'jlink', port: 0, address: '', rttTerminal } as SessionMark;
        return out;
    }

    /** A new configuration with the files picked, kept in launch.json: F5 uses it from now on */
    private async keep(folder: vscode.WorkspaceFolder | undefined, files: DebugFiles): Promise<vscode.DebugConfiguration> {
        // The one launch.json has for this ELF gets the files (its other settings kept), else a new one
        const saved = folder ? savedFor(folder, files.executable) : undefined;
        const cfg = saved ? withFiles(saved, files) : newConfiguration(files, newName(folder, files.executable));
        delete cfg[PICK_KEY];
        if (folder) {
            try {
                await saveConfiguration(folder, cfg);
                void vscode.window.showInformationMessage(t('Saved as "{0}" in .vscode/launch.json: F5 uses it from now on. To change the files: GDB-ESP32: Select Debug Files.', cfg.name));
            } catch {
                // Debugs anyway
            }
        }
        return cfg;
    }

    /**
     * The configuration's files: none chosen yet (a configuration written by
     * hand, or from a snippet), or not there, and the user picks them, kept
     * in launch.json. Not checked for existence when a preLaunchTask builds
     * them (it runs after this).
     */
    private async checkFiles(folder: vscode.WorkspaceFolder | undefined, cfg: vscode.DebugConfiguration): Promise<vscode.DebugConfiguration | undefined> {
        const value = (key: string) => (typeof cfg[key] === 'string' ? (cfg[key] as string).trim() : '');
        // Variables substitute does not know (${command:…}, ${cwd}…): VS Code resolves them, GDB says when the file is not there
        const missing = (file: string) => {
            const resolved = file === '' || cfg.preLaunchTask ? '' : substitute(file, folder);
            return resolved !== '' && !hasVariables(resolved) && !fs.existsSync(resolved);
        };
        const executable = value('executable');
        let problem: string | undefined;
        if (!executable) {
            problem = t('The debug configuration "{0}" has no "executable": choose the ELF / AXF file to debug.', String(cfg.name ?? ''));
        } else if (missing(executable)) {
            problem = t('{0} does not exist (not built yet?)', substitute(executable, folder));
        } else if (cfg.request !== 'attach' && cfg.load !== false && missing(value('loadFile'))) {
            problem = t('{0} does not exist (not built yet?)', substitute(value('loadFile'), folder));
        }
        if (!problem) {
            return cfg;
        }
        const choose = t('Choose Files…');
        if (await vscode.window.showErrorMessage(problem, choose) !== choose) {
            return undefined;
        }
        const files = await pickDebugFiles(folder, cfg);
        if (!files) {
            return undefined;
        }
        const updated = withFiles(cfg, files);
        if (folder && typeof cfg.name === 'string') {
            await saveConfiguration(folder, updated).catch(() => undefined);
        }
        return updated;
    }

    /**
     * USB / J-Link: one session at a time (its GDB server holds the probe),
     * counting one resolved but not started yet; the pickers on the way may
     * be cancelled (the token then)
     */
    private async resolveLocal(transport: 'usb' | 'jlink', folder: vscode.WorkspaceFolder | undefined, cfg: vscode.DebugConfiguration,
        token: vscode.CancellationToken | undefined): Promise<vscode.DebugConfiguration | undefined> {
        const busy = async () => {
            if (this.probeSession(transport) || [...this.adapters.values()].includes(transport)) {
                void vscode.window.showErrorMessage(transport === 'usb' ? t('A debug session already uses the USB debugger: stop it first.')
                    : t('A debug session already uses the J-Link: stop it first.'));
                return true;
            }
            if (!this.reserved(transport)) {
                return false;
            }
            // Only about to start (or it never will: the way out, should the reservation be wrong)
            const anyway = t('Start Anyway');
            const choice = await vscode.window.showWarningMessage(transport === 'usb'
                ? t('A debug session with the USB debugger is starting: a second one cannot open it.')
                : t('A debug session with the J-Link is starting: a second one cannot open it.'), anyway);
            if (choice !== anyway) {
                return true;
            }
            this.starting.delete(transport);
            return false;
        };
        if (await busy()) {
            return undefined;
        }
        const out = transport === 'usb' ? await this.resolveUsb(folder, cfg) : await this.resolveJlink(folder, cfg);
        // Checked again: another F5 may have got there while this one waited for a picker
        if (!out || token?.isCancellationRequested || await busy()) {
            return undefined;
        }
        const now = Date.now();
        this.starting.set(transport, { until: now + START_GRACE_MS, max: now + START_MAX_MS });
        return out;
    }

    /** A session resolved for this probe that has not created its debug adapter yet, and still may */
    private reserved(transport: 'usb' | 'jlink'): boolean {
        const reservation = this.starting.get(transport);
        const now = Date.now();
        if (reservation && now < reservation.max && (now < reservation.until || this.startingTasks.size > 0)) {
            return true;
        }
        this.starting.delete(transport);
        if (this.starting.size === 0) {
            this.startingTasks.clear();
        }
        return false;
    }

    /**
     * A session of ours with this probe starting: its debug adapter made, not
     * started yet, or its preLaunchTask building. (Only resolved, nothing
     * running: it may never start, another provider having cancelled it; not
     * counted, so flashing is not held up for nothing.)
     */
    probeStarting(transport: 'usb' | 'jlink'): boolean {
        return [...this.adapters.entries()].some(([id, held]) => held === transport && !this.sessions.has(id))
            || (this.reserved(transport) && this.startingTasks.size > 0);
    }

    /** Our running debug session with this probe on this computer, if any (it holds the probe then) */
    probeSession(transport: 'usb' | 'jlink'): vscode.DebugSession | undefined {
        for (const session of this.sessions.values()) {
            if ((session.configuration.gdbEsp32 as SessionMark).transport === transport) {
                return session;
            }
        }
        return undefined;
    }

    /**
     * Before debugging: the password (it also opens the GDB port to this
     * computer), the target not used over CMSIS-DAP, GDB not held by another
     * client (taking over would drop it: ask)
     */
    private async checkFree(device: Device): Promise<boolean> {
        let status;
        try {
            status = await this.manager.refreshStatus(device, true);
        } catch (error) {
            void vscode.window.showErrorMessage(t('Cannot debug through {0}: {1}', device.shortName, this.manager.describeError(error)));
            return false;
        }
        if (!status) {
            return false;
        }
        if (status.target.external) {
            void vscode.window.showErrorMessage(t('The target is in use by {0} over CMSIS-DAP: end that session first', status.target.external_host || 'CMSIS-DAP'));
            return false;
        }
        if (status.gdb?.connected && !this.sessionFor(device)) {
            const go = t('Debug anyway');
            const choice = await vscode.window.showWarningMessage(
                t('GDB on {0} is in use by {1}.', device.shortName, status.gdb.client || t('another client')),
                { modal: true, detail: t('Starting to debug takes the target over: the other client is disconnected.') }, go);
            return choice === go;
        }
        return true;
    }

    /** cortex-debug configurations of our debuggers: a ".local" target resolved, the session marked */
    private async resolveCortexDebug(cfg: vscode.DebugConfiguration): Promise<vscode.DebugConfiguration> {
        if (cfg.gdbEsp32 || cfg.servertype !== 'external' || typeof cfg.gdbTarget !== 'string' || cfg.gdbTarget.includes('${')) {
            return cfg;
        }
        const ref = parseDeviceRef(cfg.gdbTarget);
        if (!ref) {
            return cfg;
        }
        const key = deviceKey(ref.host);
        const known = this.manager.current?.key === key || this.manager.discovered.has(key)
            || [...this.manager.discovered.values()].some(d => d.address === ref.host)
            || this.manager.current?.address === ref.host;
        if (!known && !isLocalName(ref.host)) {
            return cfg;
        }
        try {
            const address = await this.manager.resolveHost(ref.host);
            const port = ref.port ?? DEFAULT_GDB_PORT;
            if (isLocalName(ref.host) && config().get<boolean>('resolveCortexDebugTargets', true)) {
                cfg.gdbTarget = `${address}:${port}`;
            }
            cfg.gdbEsp32 = { host: ref.host, port, address } as SessionMark;
            // The password, if any, opens the GDB port to this computer
            const device = this.manager.current?.key === key ? this.manager.current : new Device(ref.host, port);
            await this.manager.refreshStatus(device, true).catch(() => undefined);
        } catch {
            // Left as it is: GDB reports what fails
        }
        return cfg;
    }
}
