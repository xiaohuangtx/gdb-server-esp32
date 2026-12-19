/**
 * The debuggers: which one this workspace uses, its address, its status (kept
 * live over the /api/events WebSocket), its admin password.
 *
 * Which one is used, first found wins:
 *   1. a "device" in the debug configuration (see debug.ts)
 *   2. the gdbEsp32.device setting (a workspace may pin one)
 *   3. the one picked in this workspace (workspaceState, never in the repository)
 *   4. the one used last on this computer (globalState)
 *   5. a scan: used at once when it finds one, else the user picks
 *
 * Only 2 and 3 connect on startup: the device keeps at most 5 HTTP
 * connections, so windows that never used it do not hold one. A window left
 * in the background lets go of it after a while.
 */
import * as dns from 'dns';
import * as net from 'net';
import * as vscode from 'vscode';
import { AuthRequired, DeviceHttp, HttpError, Unreachable, hostHeader } from './core/http';
import { FoundDevice, GDB_SERVICE, browse, isLocalName, resolve as mdnsResolve } from './core/mdns';
import { HandshakeError, SimpleWebSocket } from './core/websocket';
import { decimalLooking, parseHex } from './core/flash';
import { DeviceRef, deviceKey, parseDeviceRef } from './deviceRef';
import { config, errorMessage, projectFolder, t, warnDecimal } from './util';

export { DeviceRef, deviceKey, parseDeviceRef };

export interface TargetStatus {
    attached: boolean;
    released?: string;
    state: string;
    idcode?: number;
    core?: string;
    flash?: string;
    flash_start?: number;
    flash_size?: number;
    fault?: number;
    fault_seq?: number;
    fault_monitor?: string;
    rdp_level?: number;
    error?: string;
    external?: boolean;
    external_host?: string;
}

export interface DeviceStatus {
    version?: string;
    chip?: string;
    hostname?: string;
    device?: string;
    wifi?: { ssid?: string; ip?: string; rssi?: number; hotspot?: boolean };
    swd?: { clock_khz?: number };
    target: TargetStatus;
    gdb?: { connected: boolean; client?: string; running?: boolean; watchers?: number };
    rtt?: { found: boolean; address?: number; connected: boolean; active?: boolean };
    uart?: { enabled: boolean; baud?: number; format?: string; connected: boolean };
}

export const DEFAULT_GDB_PORT = 3333;

export class Device {
    readonly key: string;
    address?: string;
    status?: DeviceStatus;
    /** Why the status is missing or stale */
    problem?: 'unreachable' | 'auth';
    problemText?: string;
    /** Status changes are pushed (WebSocket open) */
    live = false;
    /** Status requests made / the newest one applied (answers may come out of order) */
    requestSeq = 0;
    appliedSeq = 0;

    constructor(readonly host: string, readonly gdbPort = DEFAULT_GDB_PORT) {
        this.key = deviceKey(host);
    }

    /** host:port for GDB and launch.json (the name, which outlives a DHCP address) */
    get gdbTarget(): string {
        return `${this.host.includes(':') ? `[${this.host}]` : this.host}:${this.gdbPort}`;
    }

    get shortName(): string {
        return this.host.replace(/\.local\.?$/i, '');
    }
}

export interface Discovered {
    key: string;
    host: string;      // e.g. gdb-a1b2c3.local, or the IP for manual entries
    address?: string;
    port: number;
    manual: boolean;
    status?: DeviceStatus;
    note?: string;     // Why there is no status
}

const SECRET_PREFIX = 'gdbEsp32.password:';
const WORKSPACE_DEVICE = 'gdbEsp32.device';
const LAST_DEVICE = 'gdbEsp32.lastDevice';
const MANUAL_DEVICES = 'gdbEsp32.manualDevices';
const TRANSPORT = 'gdbEsp32.transport';

export type Transport = 'network' | 'usb' | 'jlink';

/** A probe on this computer (USB CMSIS-DAP through OpenOCD, or a J-Link): no network status, RTT in debug sessions only */
export function isLocalProbe(transport: Transport | undefined): boolean {
    return transport === 'usb' || transport === 'jlink';
}
const BACKGROUND_RELEASE_MS = 5 * 60 * 1000;
const PING_MS = 20000;
const LIVENESS_MS = 30000;

export interface FaultEvent {
    device: Device;
    status: DeviceStatus;
}

export class DeviceManager implements vscode.Disposable {
    private currentDevice: Device | undefined;
    /** Found by scans and added by hand, by key */
    readonly discovered = new Map<string, Discovered>();
    scanning = false;

    private readonly changeEmitter = new vscode.EventEmitter<void>();
    /** The device, its status or the list changed */
    readonly onDidChange = this.changeEmitter.event;
    private readonly faultEmitter = new vscode.EventEmitter<FaultEvent>();
    /** The target faulted (each fault once) */
    readonly onFault = this.faultEmitter.event;

    private addressCache = new Map<string, string>();
    private passwordPrompt: Promise<string | undefined> | undefined;
    /** Devices whose password was asked for on connecting (once, until picked again) */
    private passwordAsked = new Set<string>();
    private disposables: vscode.Disposable[] = [];

    // The live connection to the current device
    private wanted = false;          // Keep it live (used in this workspace)
    private suspended = false;       // Window in the background for a while
    private loopRunning = false;
    private events: SimpleWebSocket | undefined;
    private wakeUp: (() => void) | undefined;
    private wakePending = false;
    private refreshTimer: NodeJS.Timeout | undefined;
    private refreshing = false;
    private refreshAgain = false;
    private backgroundTimer: NodeJS.Timeout | undefined;
    private faultSeen: string | undefined;
    private configApplied = new Set<string>();
    private scanPromise: Promise<Discovered[]> | undefined;

    constructor(private readonly context: vscode.ExtensionContext) {
        for (const ref of this.manualRefs()) {
            this.discovered.set(deviceKey(ref.host), { key: deviceKey(ref.host), host: ref.host, port: ref.port ?? DEFAULT_GDB_PORT, manual: true });
        }
        const pinned = this.pinnedRef();
        const picked = context.workspaceState.get<DeviceRef>(WORKSPACE_DEVICE);
        const last = context.globalState.get<DeviceRef>(LAST_DEVICE);
        const ref = pinned ?? picked ?? last;
        if (ref) {
            this.currentDevice = new Device(ref.host, ref.port ?? DEFAULT_GDB_PORT);
            this.wanted = pinned !== undefined || picked !== undefined;
        }
        this.disposables.push(
            vscode.window.onDidChangeWindowState(state => this.onWindowState(state.focused)),
            vscode.workspace.onDidChangeConfiguration(e => {
                if (e.affectsConfiguration('gdbEsp32.device')) {
                    this.followPin();
                }
                if (e.affectsConfiguration('gdbEsp32.useMdns')) {
                    this.addressCache.clear();  // Resolved the other way: again, the way it is now
                }
                if (e.affectsConfiguration('gdbEsp32.ports.http')) {
                    // The live connection (WebSocket) and the status on the new port: at once, not at the next reconnect
                    this.configApplied.clear();
                    this.stopLive();
                    this.startLive();
                }
                // Views and status bar show settings (transport, target config, chip, firmware…)
                if (e.affectsConfiguration('gdbEsp32')) {
                    this.changed();
                }
                if (e.affectsConfiguration('gdbEsp32.rtt.searchRange') || e.affectsConfiguration('gdbEsp32.uart')) {
                    this.configApplied.clear();
                    if (this.currentDevice?.status) {
                        void this.applyProjectConfig(this.currentDevice);
                    }
                }
            }),
        );
        // Multi-root: another project's settings (transport, chip, pinned debugger) shown and used
        let project = projectFolder();
        this.disposables.push(vscode.window.onDidChangeActiveTextEditor(() => {
            const now = projectFolder();
            if (now !== project) {
                project = now;
                this.followPin();
                this.changed();
            }
        }));
        if (this.wanted) {
            this.startLive();
        }
    }

    /** The debugger gdbEsp32.device pins, used when it is another host, or only another port */
    private followPin(): void {
        const pin = this.pinnedRef();
        if (pin && (deviceKey(pin.host) !== this.currentDevice?.key || (pin.port ?? DEFAULT_GDB_PORT) !== this.currentDevice.gdbPort)) {
            void this.use(pin, { remember: false });
        }
    }

    dispose(): void {
        this.wanted = false;
        this.stopLive();
        clearTimeout(this.backgroundTimer);
        this.disposables.forEach(d => d.dispose());
        this.changeEmitter.dispose();
        this.faultEmitter.dispose();
    }

    get current(): Device | undefined {
        return this.currentDevice;
    }

    /**
     * Over the network (the GDB server of the ESP32), USB (the ESP32 as a
     * CMSIS-DAP probe, OpenOCD here) or a J-Link (SEGGER's tools here), for
     * the current project (multi-root: the active editor's folder):
     * gdbEsp32.transport, else what was picked in this workspace
     */
    get transport(): Transport {
        return this.transportIn(projectFolder());
    }

    /** The transport for a folder of the workspace (its gdbEsp32.transport); undefined: the first one's */
    transportIn(folder: vscode.WorkspaceFolder | undefined): Transport {
        const setting = config(folder).get<string>('transport', '');
        if (setting === 'usb' || setting === 'network' || setting === 'jlink') {
            return setting;
        }
        return this.context.workspaceState.get<Transport>(TRANSPORT) ?? 'network';
    }

    async setTransport(transport: Transport, folder = projectFolder()): Promise<void> {
        await this.rememberTransport(transport, folder);
        this.changed();
    }

    /**
     * The user's choice, for the project (multi-root: the folder) it was made
     * in. gdbEsp32.transport set to another one would hide it (the setting
     * wins): changed where it is set for that folder, other folders' own and
     * other workspaces (the user's setting) left as they are.
     */
    private async rememberTransport(transport: Transport, folder = projectFolder()): Promise<void> {
        await this.context.workspaceState.update(TRANSPORT, transport);
        const cfg = config(folder);
        const info = cfg.inspect<string>('transport');
        if (folder && info?.workspaceFolderValue !== undefined) {
            // The folder's own (it hides the workspace's)
            if (info.workspaceFolderValue !== transport) {
                await cfg.update('transport', transport, vscode.ConfigurationTarget.WorkspaceFolder);
            }
            return;
        }
        if (info?.workspaceValue !== undefined) {
            if (info.workspaceValue !== transport) {
                await cfg.update('transport', transport, vscode.ConfigurationTarget.Workspace);
            }
            return;
        }
        if (info?.globalValue && info.globalValue !== transport) {
            // The user's setting, for every workspace: hidden in this one only (changed when there is no workspace)
            await cfg.update('transport', transport, vscode.workspace.workspaceFolders?.length
                ? vscode.ConfigurationTarget.Workspace : vscode.ConfigurationTarget.Global);
        }
    }

    /** Views and status bar render again (the language changed) */
    changed(): void {
        this.changeEmitter.fire();
    }

    private pinnedRef(): DeviceRef | undefined {
        const text = config().get<string>('device', '');
        return text ? parseDeviceRef(text) : undefined;
    }

    // ---------------------------------------------------------------- choice

    manualRefs(): DeviceRef[] {
        return this.context.globalState.get<DeviceRef[]>(MANUAL_DEVICES, []);
    }

    async addManual(ref: DeviceRef): Promise<void> {
        const list = this.manualRefs().filter(r => deviceKey(r.host) !== deviceKey(ref.host));
        list.push(ref);
        await this.context.globalState.update(MANUAL_DEVICES, list);
        const key = deviceKey(ref.host);
        const old = this.discovered.get(key);
        this.discovered.set(key, { ...(old ?? {}), key, host: ref.host, port: ref.port ?? old?.port ?? DEFAULT_GDB_PORT, manual: true });
        this.changed();
    }

    async removeManual(key: string): Promise<void> {
        await this.context.globalState.update(MANUAL_DEVICES, this.manualRefs().filter(r => deviceKey(r.host) !== key));
        const item = this.discovered.get(key);
        if (item?.manual) {
            this.discovered.delete(key);
        }
        this.changed();
    }

    /** Uses this device from now on (remember: in this workspace and as the last one used) */
    async use(ref: DeviceRef, options: { remember?: boolean } = {}): Promise<Device> {
        const port = ref.port ?? this.discovered.get(deviceKey(ref.host))?.port ?? DEFAULT_GDB_PORT;
        const same = this.currentDevice && this.currentDevice.key === deviceKey(ref.host) && this.currentDevice.gdbPort === port;
        if (!same) {
            this.stopLive();
            this.currentDevice = new Device(ref.host, port);
            this.faultSeen = undefined;
            const found = this.discovered.get(this.currentDevice.key);
            if (found?.address) {
                this.currentDevice.address = found.address;
            }
        }
        if (options.remember !== false) {
            // Picked by the user: ask for its password again if it needs one
            this.passwordAsked.delete(this.currentDevice!.key);
            await this.rememberTransport('network');
            const stored: DeviceRef = { host: ref.host, port: port === DEFAULT_GDB_PORT ? undefined : port };
            await this.context.workspaceState.update(WORKSPACE_DEVICE, stored);
            await this.context.globalState.update(LAST_DEVICE, stored);
        }
        this.wanted = true;
        this.changed();
        this.startLive();
        return this.currentDevice!;
    }

    /** The device to use now, connecting to it; asks (after a scan) when there is none yet */
    async ensureDevice(pick: () => Promise<Device | undefined>): Promise<Device | undefined> {
        if (this.currentDevice) {
            this.wanted = true;
            this.startLive();
            return this.currentDevice;
        }
        return pick();
    }

    // ---------------------------------------------------------------- scan

    /** mDNS scan; each device found is reported with its status (fetched without a password) */
    scan(onUpdate?: () => void): Promise<Discovered[]> {
        if (this.scanPromise) {
            const running = this.scanPromise;
            if (onUpdate) {
                const listener = this.onDidChange(onUpdate);
                running.finally(() => listener.dispose());
            }
            return running;
        }
        this.scanPromise = this.doScan(onUpdate).finally(() => {
            this.scanPromise = undefined;
        });
        return this.scanPromise;
    }

    private async doScan(onUpdate?: () => void): Promise<Discovered[]> {
        this.scanning = true;
        void vscode.commands.executeCommand('setContext', 'gdbEsp32.scanning', true);
        this.changed();
        const update = () => {
            this.changed();
            onUpdate?.();
        };
        const pending: Promise<void>[] = [];
        const found = new Set<string>();
        // Manual entries: their status too
        for (const item of this.discovered.values()) {
            if (item.manual) {
                pending.push(this.probe(item).then(update));
            }
        }
        try {
            if (config().get<boolean>('useMdns', true)) {
                const timeout = config().get<number>('scanTimeout', 2000);
                await browse(GDB_SERVICE, timeout, (answer: FoundDevice) => {
                    // No host name (its SRV record lost): known by its address, key and host alike
                    const host = answer.host || answer.address;
                    if (!host) {
                        return;
                    }
                    const key = deviceKey(host);
                    found.add(key);
                    const old = this.discovered.get(key);
                    const item: Discovered = {
                        key, host, address: answer.address,
                        port: answer.port || DEFAULT_GDB_PORT, manual: old?.manual ?? false, status: old?.status,
                    };
                    this.discovered.set(key, item);
                    if (answer.address) {
                        this.addressCache.set(key, answer.address);
                    }
                    update();
                    pending.push(this.probe(item).then(update));
                });
                // Gone since the last scan (the current one stays, with its own status)
                for (const [key, item] of this.discovered) {
                    if (!item.manual && !found.has(key) && key !== this.currentDevice?.key) {
                        this.discovered.delete(key);
                    }
                }
            }
            await Promise.all(pending);
        } finally {
            this.scanning = false;
            void vscode.commands.executeCommand('setContext', 'gdbEsp32.scanning', false);
            this.changed();
        }
        // What this scan found (and the manual entries): the current device stays listed, not counted when silent
        return [...this.discovered.values()].filter(item => item.manual || found.has(item.key));
    }

    /** Status of a listed device, without asking for a password (it may not be ours) */
    private async probe(item: Discovered): Promise<void> {
        try {
            const address = item.address ?? await this.resolveHost(item.host);
            item.address = address;
            const password = await this.getPassword(item.key);
            const http = new DeviceHttp(address, this.httpPort(), password);
            item.status = await http.get<DeviceStatus>('/api/status', 3000);
            item.note = undefined;
            if (this.currentDevice?.key === item.key && !this.currentDevice.status) {
                this.currentDevice.status = item.status;
            }
        } catch (error) {
            item.status = undefined;
            item.note = error instanceof AuthRequired ? t('Admin password set') : t('Not reachable');
        }
    }

    // ---------------------------------------------------------------- addresses

    httpPort(): number {
        return config().get<number>('ports.http', 80);
    }

    /** IPv4 of a host: IPs as they are, ".local" names by our own mDNS query first */
    async resolveHost(host: string, fresh = false): Promise<string> {
        if (net.isIP(host)) {
            return host;
        }
        const key = deviceKey(host);
        if (!fresh) {
            const cached = this.addressCache.get(key);
            if (cached) {
                return cached;
            }
        }
        let address: string | undefined;
        if (isLocalName(host) && config().get<boolean>('useMdns', true)) {
            address = await mdnsResolve(host, 1500);
        }
        if (!address) {
            try {
                address = (await dns.promises.lookup(host, { family: 4 })).address;
            } catch {
                try {
                    address = (await dns.promises.lookup(host)).address;
                } catch {
                    throw new Unreachable(t('Cannot resolve {0}: the debugger is off, or on another network. Use its IP address instead.', host));
                }
            }
        }
        this.addressCache.set(key, address);
        return address;
    }

    async address(device: Device, fresh = false): Promise<string> {
        device.address = await this.resolveHost(device.host, fresh);
        return device.address;
    }

    /** "ip:port" for GDB */
    async gdbAddress(device: Device): Promise<string> {
        const address = await this.address(device);
        return `${address.includes(':') ? `[${address}]` : address}:${device.gdbPort}`;
    }

    // ---------------------------------------------------------------- password

    getPassword(key: string): Thenable<string | undefined> {
        return this.context.secrets.get(SECRET_PREFIX + key);
    }

    async setPassword(key: string, password: string | undefined): Promise<void> {
        if (password) {
            await this.context.secrets.store(SECRET_PREFIX + key, password);
        } else {
            await this.context.secrets.delete(SECRET_PREFIX + key);
        }
        if (this.currentDevice?.key === key) {
            this.currentDevice.problem = undefined;
            this.changed();
            this.wake();
        }
    }

    /** Asks for the admin password (once at a time); undefined when cancelled */
    promptPassword(device: Device, wrong: boolean): Promise<string | undefined> {
        if (!this.passwordPrompt) {
            this.passwordPrompt = (async () => {
                const password = await vscode.window.showInputBox({
                    title: t('Admin password of {0}', device.shortName),
                    prompt: wrong ? t('Wrong password, try again (user name: admin)') : t('{0} has an admin password. It is kept in the system keychain.', device.shortName),
                    password: true,
                    ignoreFocusOut: true,
                });
                if (password) {
                    await this.setPassword(device.key, password);
                }
                return password;
            })().finally(() => {
                this.passwordPrompt = undefined;
            });
        }
        return this.passwordPrompt;
    }

    /**
     * Connecting found an admin password set: asks for it right away (once;
     * cancelled, the status bar's key icon asks again). Does not wait for the
     * answer: setPassword() wakes the connection up.
     */
    private askPasswordOnConnect(device: Device): void {
        if (this.passwordAsked.has(device.key)) {
            return;
        }
        this.passwordAsked.add(device.key);
        void (async () => {
            const saved = await this.getPassword(device.key);
            if (device === this.currentDevice) {
                await this.promptPassword(device, saved !== undefined);
            }
        })().catch(() => undefined);
    }

    /** An HTTP client for the device, with its saved password */
    async http(device: Device): Promise<DeviceHttp> {
        return new DeviceHttp(await this.address(device), this.httpPort(), await this.getPassword(device.key));
    }

    /**
     * Runs a request, asking for the password on 401 (interactive). A request
     * with the right password also opens the debug ports (GDB, RTT, serial)
     * to this computer, as the device's access control grants them.
     */
    async withAuth<T>(device: Device, op: (http: DeviceHttp) => Promise<T>, interactive = true): Promise<T> {
        let wrong = false;
        for (let attempt = 0; ; attempt++) {
            let http: DeviceHttp;
            try {
                http = await this.http(device);
            } catch (error) {
                device.problem = 'unreachable';
                device.problemText = error instanceof Unreachable ? unreachableReason(error) : errorMessage(error);
                throw error;
            }
            try {
                const result = await op(http);
                if (device.problem === 'auth') {
                    device.problem = undefined;
                    this.changed();
                }
                return result;
            } catch (error) {
                if (error instanceof Unreachable && error.notSent && attempt === 0 && !net.isIP(device.host)) {
                    this.addressCache.delete(device.key);  // The address may have changed (DHCP)
                    continue;
                }
                if (!(error instanceof AuthRequired)) {
                    throw error;
                }
                device.problem = 'auth';
                this.changed();
                if (!interactive || attempt >= 3) {
                    throw error;
                }
                const password = await this.promptPassword(device, wrong || http.password !== undefined);
                if (!password) {
                    throw error;
                }
                wrong = true;
            }
        }
    }

    // ---------------------------------------------------------------- status

    async refreshStatus(device = this.currentDevice, interactive = false): Promise<DeviceStatus | undefined> {
        if (!device) {
            return undefined;
        }
        const seq = ++device.requestSeq;
        try {
            const status = await this.withAuth(device, http => http.get<DeviceStatus>('/api/status', 5000), interactive);
            // Requests overlap (events, commands): an older answer must not undo a newer one
            if (seq > device.appliedSeq) {
                device.appliedSeq = seq;
                this.applyStatus(device, status);
            }
            return status;
        } catch (error) {
            if (seq < device.appliedSeq) {
                throw error;  // A newer request already answered
            }
            if (error instanceof AuthRequired) {
                device.problem = 'auth';
            } else {
                device.problem = 'unreachable';
                device.problemText = error instanceof Unreachable ? unreachableReason(error) : errorMessage(error);
            }
            this.changed();
            throw error;
        }
    }

    private applyStatus(device: Device, status: DeviceStatus): void {
        device.status = status;
        device.problem = undefined;
        device.problemText = undefined;
        const listed = this.discovered.get(device.key);
        if (listed) {
            listed.status = status;
            listed.address = device.address;
            listed.note = undefined;
        }
        if (device === this.currentDevice) {
            const target = status.target;
            const faulted = (target.fault ?? 0) !== 0 || target.fault_monitor === 'caught';
            const mark = faulted ? `${target.fault_seq ?? ''}:${target.fault ?? ''}` : undefined;
            if (faulted && mark !== this.faultSeen) {
                this.faultSeen = mark;
                this.faultEmitter.fire({ device, status });
            } else if (!faulted) {
                this.faultSeen = undefined;
            }
            if (!this.configApplied.has(device.key)) {
                void this.applyProjectConfig(device);
            }
        }
        this.changed();
    }

    /**
     * Refreshes soon: several events in a row make one request, and events
     * while one is out make one more after it (never two at once: the device
     * has few connections)
     */
    private scheduleRefresh(device: Device): void {
        if (this.refreshing) {
            this.refreshAgain = true;
            return;
        }
        if (this.refreshTimer) {
            return;
        }
        this.refreshTimer = setTimeout(() => {
            this.refreshTimer = undefined;
            if (device !== this.currentDevice) {
                return;
            }
            this.refreshing = true;
            this.refreshStatus(device).catch(() => undefined).finally(() => {
                this.refreshing = false;
                if (this.refreshAgain) {
                    this.refreshAgain = false;
                    // Asked for while this one was out, maybe for a device chosen meanwhile
                    if (this.currentDevice) {
                        this.scheduleRefresh(this.currentDevice);
                    }
                }
            });
        }, 150);
    }

    /**
     * The project's RTT search range and serial settings, when it sets them
     * (gdbEsp32.rtt.searchRange, gdbEsp32.uart.*): sent once per device and
     * session, only what differs.
     */
    async applyProjectConfig(device: Device): Promise<void> {
        this.configApplied.add(device.key);
        const cfg = config();
        const range = cfg.get<string>('rtt.searchRange', '').trim();
        const baud = cfg.get<number | null>('uart.baud', null);
        const format = cfg.get<string>('uart.format', '').trim().toUpperCase();
        if (!range && !baud && !format) {
            return;
        }
        warnDecimal('rtt.searchRange', range, decimalLooking(range));
        try {
            await this.withAuth(device, async http => {
                const current = await http.get<Record<string, any>>('/api/config');
                const body: Record<string, any> = {};
                if (range) {
                    // Hex with or without 0x, as the setting's pattern
                    const [start, size] = range.split(/\s+/).map(parseHex);
                    if (current.rtt_search_start !== start || current.rtt_search_size !== size) {
                        body.rtt_search_start = start;
                        body.rtt_search_size = size;
                    }
                }
                if ('uart_baud' in current) {
                    if (baud && current.uart_baud !== baud) {
                        body.uart_baud = baud;
                    }
                    const f = /^([5-8])([NOE])(1|1\.5|2)$/.exec(format);
                    if (f) {
                        if (current.uart_data_bits !== Number(f[1])) {
                            body.uart_data_bits = Number(f[1]);
                        }
                        if (current.uart_parity !== f[2]) {
                            body.uart_parity = f[2];
                        }
                        if (current.uart_stop_bits !== Number(f[3])) {
                            body.uart_stop_bits = Number(f[3]);
                        }
                    }
                }
                if (Object.keys(body).length) {
                    await http.post('/api/config', body);
                }
            }, false);
        } catch (error) {
            void vscode.window.showWarningMessage(t('Could not apply the project\'s debugger settings to {0}: {1}', device.shortName, errorMessage(error)));
        }
    }

    // ---------------------------------------------------------------- live connection

    /** Connects to the current device (if it should be live) and keeps its status current */
    startLive(): void {
        if (!this.wanted || !this.currentDevice || this.loopRunning) {
            // Cuts a backoff short; nothing to do while the loop holds the WebSocket
            const sleeping = this.wakeUp;
            this.wakeUp = undefined;
            sleeping?.();
            return;
        }
        void this.liveLoop(this.currentDevice);
    }

    private stopLive(): void {
        this.events?.close();
        this.events = undefined;
        clearTimeout(this.refreshTimer);
        this.refreshTimer = undefined;
        this.wake();
    }

    /** Ends the loop's current sleep; when it is not sleeping, its next sleep is skipped */
    private wake(): void {
        const wake = this.wakeUp;
        this.wakeUp = undefined;
        if (wake) {
            wake();
        } else {
            this.wakePending = true;
        }
    }

    private sleep(ms: number): Promise<void> {
        if (this.wakePending) {
            this.wakePending = false;
            return Promise.resolve();
        }
        return new Promise(resolve => {
            const timer = setTimeout(() => {
                this.wakeUp = undefined;
                resolve();
            }, ms);
            this.wakeUp = () => {
                clearTimeout(timer);
                resolve();
            };
        });
    }

    private onWindowState(focused: boolean): void {
        clearTimeout(this.backgroundTimer);
        if (focused) {
            if (this.suspended) {
                this.suspended = false;
                this.startLive();
            }
            return;
        }
        this.backgroundTimer = setTimeout(() => {
            if (vscode.debug.activeDebugSession) {
                return;  // Debugging: the fault notification still matters
            }
            this.suspended = true;
            if (this.currentDevice) {
                this.currentDevice.live = false;
            }
            this.stopLive();
            this.changed();
        }, BACKGROUND_RELEASE_MS);
    }

    private async liveLoop(device: Device): Promise<void> {
        this.loopRunning = true;
        let backoff = 1000;
        let wsRetryAt = 0;
        const active = () => this.wanted && !this.suspended && device === this.currentDevice;
        try {
            while (active()) {
                try {
                    await this.refreshStatus(device);
                    backoff = 1000;
                } catch (error) {
                    if (error instanceof AuthRequired) {
                        this.askPasswordOnConnect(device);
                        // Waits for the password (setPassword wakes it up)
                        await this.sleep(60000);
                    } else {
                        await this.sleep(backoff);
                        backoff = Math.min(backoff * 2, 30000);
                    }
                    continue;
                }
                if (!active()) {
                    break;
                }
                if (Date.now() < wsRetryAt) {
                    // No WebSocket (older firmware, a proxy): poll
                    await this.sleep(3000);
                    continue;
                }
                try {
                    await this.runEvents(device, active);
                } catch (error) {
                    if (error instanceof HandshakeError && error.status === 401) {
                        device.problem = 'auth';
                        this.changed();
                        this.askPasswordOnConnect(device);
                        await this.sleep(60000);
                    } else {
                        wsRetryAt = Date.now() + 30000;
                    }
                }
            }
        } finally {
            device.live = false;
            this.loopRunning = false;
            this.changed();
            // Another device was chosen, or the window came back, while this one stopped
            if (this.wanted && !this.suspended && this.currentDevice) {
                this.startLive();
            }
        }
    }

    /** Holds the WebSocket open until it closes or the device changes */
    private async runEvents(device: Device, active: () => boolean): Promise<void> {
        const address = await this.address(device);
        const host = hostHeader(address, this.httpPort());
        const headers: Record<string, string> = { Host: host, Origin: `http://${host}` };
        const password = await this.getPassword(device.key);
        if (password) {
            headers.Authorization = 'Basic ' + Buffer.from('admin:' + password, 'utf8').toString('base64');
        }
        const ws = await SimpleWebSocket.connect({ address, port: this.httpPort(), path: '/api/events', headers });
        if (!active()) {
            ws.close();
            return;
        }
        this.events = ws;
        device.live = true;
        this.changed();
        // Whatever changed while connecting
        this.scheduleRefresh(device);
        // Keeps the device from purging the socket as idle; and since a dead link (Wi-Fi
        // gone, device off) would only close after TCP gives up (minutes), a quiet
        // WebSocket is checked with a status request
        let heard = Date.now();
        let checking = false;
        const ping = setInterval(() => {
            ws.send('ping');
            if (checking || Date.now() - heard < LIVENESS_MS) {
                return;
            }
            checking = true;
            this.refreshStatus(device).then(() => {
                heard = Date.now();
            }, error => {
                if (error instanceof Unreachable) {
                    ws.close();
                }
            }).finally(() => {
                checking = false;
            });
        }, PING_MS);
        try {
            await new Promise<void>(resolve => {
                ws.on('message', (text: string) => {
                    heard = Date.now();
                    let type: string | undefined;
                    try {
                        type = JSON.parse(text).type;
                    } catch {
                        return;
                    }
                    if (type === 'status') {
                        this.scheduleRefresh(device);
                    }
                });
                ws.on('close', () => resolve());
                // Closed before the listener was there; stopLive() or a device change meanwhile
                if (ws.isClosed) {
                    resolve();
                } else if (!active()) {
                    ws.close();
                }
            });
        } finally {
            clearInterval(ping);
            if (this.events === ws) {
                this.events = undefined;
            }
            device.live = false;
            this.changed();
        }
        if (active()) {
            await this.sleep(1000);
        }
    }

    // ---------------------------------------------------------------- helpers for commands

    /** Device error to show: the device's own reason, or ours */
    describeError(error: unknown): string {
        if (error instanceof AuthRequired) {
            return t('The admin password is needed (GDB-ESP32: Set Admin Password).');
        }
        if (error instanceof HttpError) {
            return error.message;
        }
        if (error instanceof Unreachable) {
            return t('Cannot reach the debugger: {0}', unreachableReason(error));
        }
        return errorMessage(error);
    }
}

/** Why the debugger could not be reached, in the UI language (the system's message for the rest) */
function unreachableReason(error: Unreachable): string {
    if (error.timeoutS !== undefined) {
        return t('no answer in {0} s', error.timeoutS);
    }
    switch (error.code) {
        case 'ECONNREFUSED': return t('connection refused');
        case 'ECONNRESET': return t('connection reset');
        case 'ETIMEDOUT': return t('connection timed out');
        case 'EHOSTUNREACH':
        case 'ENETUNREACH': return t('no route to it (another network?)');
        case 'ENOTFOUND':
        case 'EAI_AGAIN': return t('host name not found');
        default: return error.message;
    }
}
