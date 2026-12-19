/**
 * RTT (19021) and serial (19022) as VS Code terminals. Typing is edited
 * locally and sent a line at a time (Enter); the line ending comes from the
 * settings. Each port takes one client: when another one replaces ours (nc,
 * another window), the terminal says so and waits for Enter to take it back.
 */
import * as net from 'net';
import * as vscode from 'vscode';
import { Device, DeviceManager } from './device';
import { AuthRequired } from './core/http';
import { LINE_ENDINGS, OutputFormatter, parseHexBytes } from './core/stream';
import { config, errorMessage, t } from './util';

export type TerminalKind = 'rtt' | 'uart';

const DIM = '\x1b[2m';
const YELLOW = '\x1b[33m';
const RESET = '\x1b[0m';
const MAX_RETRY_MS = 10000;

/** Columns a text takes in the terminal (CJK and the like take two) */
function columns(text: string): number {
    let n = 0;
    for (const ch of text) {
        const c = ch.codePointAt(0)!;
        n += (c >= 0x1100 && (c <= 0x115f || (c >= 0x2e80 && c <= 0xa4cf) || (c >= 0xac00 && c <= 0xd7a3) ||
            (c >= 0xf900 && c <= 0xfaff) || (c >= 0xfe30 && c <= 0xfe4f) || (c >= 0xff00 && c <= 0xff60) ||
            (c >= 0xffe0 && c <= 0xffe6) || (c >= 0x1f300 && c <= 0x1faff) || (c >= 0x20000 && c <= 0x3fffd))) ? 2 : 1;
    }
    return n;
}

/** Moves back over the typed text and clears it */
function erase(text: string): string {
    return text ? `\x1b[${columns(text)}D\x1b[K` : '';
}

class PortTerminal implements vscode.Pseudoterminal {
    private readonly writeEmitter = new vscode.EventEmitter<string>();
    readonly onDidWrite = this.writeEmitter.event;
    private readonly closeEmitter = new vscode.EventEmitter<number | void>();
    readonly onDidClose = this.closeEmitter.event;

    private socket: net.Socket | undefined;
    private formatter: OutputFormatter;
    private input = '';
    private opened = false;
    private disposed = false;
    private waitingForEnter = false;
    private retryTimer: NodeJS.Timeout | undefined;
    private retryMs = 1000;
    private attempts = 0;
    private connectedAt = 0;
    private received = false;
    private shownHints = new Set<string>();

    constructor(readonly kind: TerminalKind, readonly device: Device, private readonly manager: DeviceManager) {
        const cfg = config();
        this.formatter = new OutputFormatter({ rtt: kind === 'rtt', timestamps: cfg.get<boolean>('terminal.timestamps', false), hex: false });
    }

    get hex(): boolean {
        return this.formatter.options.hex;
    }

    get timestamps(): boolean {
        return this.formatter.options.timestamps;
    }

    open(): void {
        this.opened = true;
        void this.connect();
    }

    close(): void {
        this.disposed = true;
        clearTimeout(this.retryTimer);
        this.socket?.destroy();
        this.socket = undefined;
    }

    private port(): number {
        return config().get<number>(this.kind === 'rtt' ? 'ports.rtt' : 'ports.uart', this.kind === 'rtt' ? 19021 : 19022);
    }

    /** Output from the device, with the line being typed kept below it */
    private write(text: string): void {
        if (!this.opened || !text) {
            return;
        }
        if (this.input) {
            // Takes the typed text off, writes, puts it back
            this.writeEmitter.fire(erase(this.input) + text + this.input);
        } else {
            this.writeEmitter.fire(text);
        }
    }

    /** A line of our own (dim / yellow), on a line of its own */
    private note(text: string, color = DIM): void {
        this.write(this.formatter.newLine() + `${color}${text}${RESET}\r\n`);
    }

    private hint(key: string, text: string): void {
        if (!this.shownHints.has(key)) {
            this.shownHints.add(key);
            this.note(text);
        }
    }

    async connect(): Promise<void> {
        if (this.disposed) {
            return;
        }
        // Only the newest attempt goes on (Enter or a retry while one waits for the status
        // or a password): two sockets would replace each other on the device
        const attempt = ++this.attempts;
        clearTimeout(this.retryTimer);
        this.waitingForEnter = false;
        this.socket?.destroy();
        this.socket = undefined;
        const name = this.kind === 'rtt' ? 'RTT' : t('serial port');
        let address: string;
        try {
            // An authenticated request first: it opens the debug ports to this computer
            const status = await this.manager.refreshStatus(this.device, true);
            if (this.kind === 'uart' && status?.uart && !status.uart.enabled) {
                this.note(t('The debugger\'s firmware has the serial bridge disabled (menuconfig "UART bridge").'), YELLOW);
                this.waitForEnter();
                return;
            }
            if (this.kind === 'rtt' && status?.rtt && !status.rtt.found) {
                this.hint('rtt-search', t('No RTT control block found yet: it shows up once the firmware runs (with SEGGER RTT linked in). Outside the search range? Set gdbEsp32.rtt.searchRange.'));
            }
            address = this.device.address ?? await this.manager.address(this.device);
        } catch (error) {
            if (attempt !== this.attempts) {
                return;
            }
            this.note(t('Cannot connect to {0}: {1}', this.device.shortName, this.manager.describeError(error)), YELLOW);
            if (error instanceof AuthRequired) {
                // The password prompt cancelled (or wrong again): retrying would ask every few seconds
                this.waitForEnter();
            } else {
                this.retry();
            }
            return;
        }
        if (this.disposed || attempt !== this.attempts) {
            return;
        }
        const socket = net.connect({ host: address, port: this.port() });
        this.socket = socket;
        this.connectedAt = 0;
        socket.setNoDelay(true);
        socket.setKeepAlive(true, 10000);
        socket.on('connect', () => {
            this.connectedAt = Date.now();
            this.received = false;
            this.retryMs = 1000;
            this.note(t('Connected to {0} of {1}', name, `${this.device.shortName} (${address}:${this.port()})`));
        });
        socket.on('data', (data: Buffer) => {
            this.received = true;
            this.write(this.formatter.push(data));
        });
        socket.on('error', () => undefined);
        socket.on('close', () => {
            if (this.socket !== socket || this.disposed) {
                return;
            }
            this.socket = undefined;
            void this.onLost(this.connectedAt);
        });
    }

    private async onLost(connectedAt: number): Promise<void> {
        const name = this.kind === 'rtt' ? 'RTT' : t('serial port');
        if (!connectedAt) {
            this.note(t('Cannot connect to the {0} port of {1}', name, this.device.shortName), YELLOW);
            this.retry();
            return;
        }
        // Closed right away with nothing received: not let in, or replaced at once
        const attempt = this.attempts;
        const status = await this.manager.refreshStatus(this.device).catch(() => undefined);
        // Reconnected (Enter, the command) or closed meanwhile: that one goes on, not this
        if (this.disposed || attempt !== this.attempts || this.socket) {
            return;
        }
        const taken = this.kind === 'rtt' ? status?.rtt?.connected : status?.uart?.connected;
        if (status && taken) {
            this.note(t('Another client took over the {0} port (one client at a time). Press Enter to take it back.', name), YELLOW);
            this.waitForEnter();
            return;
        }
        if (Date.now() - connectedAt < 1000 && !this.received && status) {
            this.note(t('The debugger closed the connection: its access control may not let this computer in (admin page, Access).'), YELLOW);
            this.waitForEnter();
            return;
        }
        this.note(t('Disconnected from {0}', this.device.shortName), YELLOW);
        this.retry();
    }

    private waitForEnter(): void {
        this.waitingForEnter = true;
        this.note(t('Press Enter to connect again.'));
    }

    private retry(): void {
        if (this.disposed) {
            return;
        }
        const seconds = Math.round(this.retryMs / 1000);
        this.note(t('Connecting again in {0} s (Enter: now)', seconds));
        this.waitingForEnter = true;
        this.retryTimer = setTimeout(() => void this.connect(), this.retryMs);
        this.retryMs = Math.min(this.retryMs * 2, MAX_RETRY_MS);
    }

    reconnect(): void {
        if (!this.opened || this.disposed) {
            return;  // Not shown yet: it connects when it is
        }
        this.retryMs = 1000;
        void this.connect();
    }

    toggleHex(): boolean {
        this.write(this.formatter.newLine());
        this.formatter.options.hex = !this.formatter.options.hex;
        this.note(this.formatter.options.hex ? t('Hex display on: typed lines are sent as hex bytes too ("05 10 FF")') : t('Hex display off'));
        return this.formatter.options.hex;
    }

    toggleTimestamps(): boolean {
        return this.setTimestamps(!this.formatter.options.timestamps);
    }

    setTimestamps(on: boolean): boolean {
        if (this.formatter.options.timestamps !== on) {
            this.formatter.options.timestamps = on;
            this.note(on ? t('Timestamps on') : t('Timestamps off'));
        }
        return on;
    }

    handleInput(data: string): void {
        if (this.waitingForEnter && /^(\r\n?|\n)$/.test(data)) {
            this.reconnect();
            return;
        }
        let previous = '';
        for (const ch of data) {
            const after = previous;
            previous = ch;
            if (ch === '\n' && after === '\r') {
                continue;  // CR LF (pasted text, sendText): one line end
            }
            if (ch === '\r' || ch === '\n') {
                this.sendLine();
            } else if (ch === '\x7f' || ch === '\b') {
                if (this.input) {
                    const chars = [...this.input];
                    const last = chars.pop()!;
                    this.input = chars.join('');
                    this.writeEmitter.fire(columns(last) === 2 ? '\b\b  \b\b' : '\b \b');
                }
            } else if (ch === '\x03') {
                // Ctrl+C: drops the line being typed
                this.writeEmitter.fire(erase(this.input));
                this.input = '';
            } else if (ch === '\x1b') {
                // Arrow keys and the like: not supported, dropped
                return;
            } else if (ch >= ' ') {
                this.input += ch;
                this.writeEmitter.fire(ch);
            }
        }
    }

    private sendLine(): void {
        const line = this.input;
        this.writeEmitter.fire(erase(line));
        this.input = '';
        let data: Buffer;
        const ending = LINE_ENDINGS[config().get<string>(this.kind === 'rtt' ? 'rtt.lineEnding' : 'uart.lineEnding', 'lf')] ?? '\n';
        if (this.hex) {
            try {
                data = parseHexBytes(line);
            } catch (error) {
                this.note(errorMessage(error), YELLOW);
                return;
            }
        } else {
            data = Buffer.from(line + ending, 'utf8');
        }
        if (!this.socket || this.socket.connecting) {
            this.note(t('Not connected: "{0}" was not sent', line), YELLOW);
            return;
        }
        if (data.length) {
            this.socket.write(data);
        }
        this.write(this.formatter.newLine() + `${DIM}→ ${line}${RESET}\r\n`);
    }
}

/** One terminal per port and device; opening again shows the same one */
export class Terminals implements vscode.Disposable {
    private readonly open = new Map<string, { terminal: vscode.Terminal; pty: PortTerminal }>();
    private readonly disposables: vscode.Disposable[] = [];

    constructor(private readonly manager: DeviceManager) {
        this.disposables.push(
            vscode.window.onDidCloseTerminal(terminal => {
                for (const [key, entry] of this.open) {
                    if (entry.terminal === terminal) {
                        this.open.delete(key);
                    }
                }
                this.updateContext();
            }),
            vscode.window.onDidChangeActiveTerminal(() => this.updateContext()),
            // Settings apply to the open terminals at once
            vscode.workspace.onDidChangeConfiguration(e => {
                const timestamps = e.affectsConfiguration('gdbEsp32.terminal.timestamps');
                const rttPort = e.affectsConfiguration('gdbEsp32.ports.rtt');
                const uartPort = e.affectsConfiguration('gdbEsp32.ports.uart');
                for (const { pty } of this.open.values()) {
                    if (timestamps) {
                        pty.setTimestamps(config().get<boolean>('terminal.timestamps', false));
                    }
                    if ((pty.kind === 'rtt' && rttPort) || (pty.kind === 'uart' && uartPort)) {
                        pty.reconnect();
                    }
                }
            }),
        );
    }

    dispose(): void {
        this.disposables.forEach(d => d.dispose());
        for (const entry of this.open.values()) {
            entry.terminal.dispose();
        }
    }

    private updateContext(): void {
        void vscode.commands.executeCommand('setContext', 'gdbEsp32.terminalActive', this.active() !== undefined);
    }

    /** Ours, if the active terminal is one */
    active(): PortTerminal | undefined {
        const terminal = vscode.window.activeTerminal;
        for (const entry of this.open.values()) {
            if (entry.terminal === terminal) {
                return entry.pty;
            }
        }
        return undefined;
    }

    show(kind: TerminalKind, device: Device, preserveFocus = false): void {
        const key = `${kind}:${device.key}`;
        let entry = this.open.get(key);
        if (!entry) {
            const pty = new PortTerminal(kind, device, this.manager);
            const terminal = vscode.window.createTerminal({
                name: `${kind === 'rtt' ? 'RTT' : t('Serial')} · ${device.shortName}`,
                pty,
                iconPath: new vscode.ThemeIcon(kind === 'rtt' ? 'terminal' : 'plug'),
                isTransient: true,
            });
            entry = { terminal, pty };
            this.open.set(key, entry);
        }
        entry.terminal.show(preserveFocus);
        this.updateContext();
    }

    /** Closes the terminal of this port of a debugger (by its key), if open */
    close(kind: TerminalKind, deviceKey: string): void {
        const key = `${kind}:${deviceKey}`;
        const entry = this.open.get(key);
        if (entry) {
            this.open.delete(key);
            entry.terminal.dispose();
            this.updateContext();
        }
    }

    isOpen(kind: TerminalKind, device: Device): boolean {
        return this.open.has(`${kind}:${device.key}`);
    }
}
