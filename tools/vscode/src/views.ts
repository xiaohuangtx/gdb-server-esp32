/** The activity bar's two views: the debuggers, and what can be done with the current one */
import * as path from 'path';
import * as vscode from 'vscode';
import { DEFAULT_GDB_PORT, DeviceManager, Discovered, isLocalProbe } from './device';
import { describeDebugFiles, describeSvd } from './debugFiles';
import { describeListed, detailRows, summarize } from './present';
import { config, t } from './util';

type DeviceNode = { kind: 'device'; item: Discovered; current: boolean } | { kind: 'detail'; label: string; value: string } | { kind: 'usb' } | { kind: 'jlink' };

/** What USB debugging uses (from the settings): [label, value] */
function usbRows(): Array<[string, string]> {
    const cfg = config();
    const rows: Array<[string, string]> = [
        [t('Target config'), cfg.get<string>('usb.target', '') || t('not chosen yet')],
        ['SWD', `${cfg.get<number>('usb.speed', 4000)} kHz`],
        ['VID:PID', cfg.get<string>('usb.vidpid', '') || t('any CMSIS-DAP')],
    ];
    const serial = cfg.get<string>('usb.serial', '');
    if (serial) {
        rows.push([t('Serial number'), serial]);
    }
    const tapid = cfg.get<string>('usb.cputapid', '');
    if (tapid) {
        rows.push(['CPUTAPID', tapid]);
    }
    return rows;
}

/** What J-Link debugging uses (from the settings): [label, value] */
function jlinkRows(): Array<[string, string]> {
    const cfg = config();
    const rows: Array<[string, string]> = [
        [t('Device'), cfg.get<string>('jlink.device', '') || t('not chosen yet')],
        ['SWD', `${cfg.get<number>('jlink.speed', 4000)} kHz`],
    ];
    const serial = cfg.get<string>('jlink.serial', '');
    if (serial) {
        rows.push([t('Serial number'), serial]);
    }
    return rows;
}

export class DevicesView implements vscode.TreeDataProvider<DeviceNode>, vscode.Disposable {
    private readonly emitter = new vscode.EventEmitter<DeviceNode | undefined>();
    readonly onDidChangeTreeData = this.emitter.event;
    private readonly listener: vscode.Disposable;

    constructor(private readonly manager: DeviceManager) {
        this.listener = manager.onDidChange(() => this.emitter.fire(undefined));
    }

    dispose(): void {
        this.listener.dispose();
        this.emitter.dispose();
    }

    getChildren(node?: DeviceNode): DeviceNode[] {
        if (!node) {
            const transport = this.manager.transport;
            const local = isLocalProbe(transport);
            const current = local ? undefined : this.manager.current;
            const list = [...this.manager.discovered.values()];
            if (current && !this.manager.discovered.has(current.key)) {
                list.push({ key: current.key, host: current.host, port: current.gdbPort, manual: false, address: current.address, status: current.status });
            }
            list.sort((a, b) => (a.key === current?.key ? -1 : b.key === current?.key ? 1 : a.host.localeCompare(b.host)));
            const nodes: DeviceNode[] = list.map(item => ({ kind: 'device', item, current: item.key === current?.key }));
            return transport === 'usb' ? [{ kind: 'usb' }, ...nodes] : transport === 'jlink' ? [{ kind: 'jlink' }, ...nodes] : nodes;
        }
        if (node.kind === 'usb' || node.kind === 'jlink') {
            return (node.kind === 'usb' ? usbRows() : jlinkRows()).map(([label, value]) => ({ kind: 'detail', label, value }));
        }
        if (node.kind === 'device' && node.current && this.manager.current && this.manager.transport === 'network') {
            return detailRows(this.manager.current).map(([label, value]) => ({ kind: 'detail', label, value }));
        }
        return [];
    }

    getTreeItem(node: DeviceNode): vscode.TreeItem {
        if (node.kind === 'usb') {
            const item = new vscode.TreeItem('USB', vscode.TreeItemCollapsibleState.Expanded);
            item.id = 'usb';
            item.description = t('CMSIS-DAP, through OpenOCD');
            item.iconPath = new vscode.ThemeIcon('plug', new vscode.ThemeColor('charts.green'));
            item.contextValue = 'usb.current';
            item.tooltip = t('The debugger plugged into this computer by its native USB port (ESP32-S2 / S3 / S31); needs OpenOCD 0.12+');
            return item;
        }
        if (node.kind === 'jlink') {
            const item = new vscode.TreeItem('J-Link', vscode.TreeItemCollapsibleState.Expanded);
            item.id = 'jlink';
            item.description = t('through SEGGER J-Link tools');
            item.iconPath = new vscode.ThemeIcon('debug-alt', new vscode.ThemeColor('charts.green'));
            item.contextValue = 'jlink.current';
            item.tooltip = t('A SEGGER J-Link probe plugged into this computer; needs the J-Link Software Pack');
            return item;
        }
        if (node.kind === 'detail') {
            const item = new vscode.TreeItem(node.label);
            item.description = node.value;
            item.tooltip = `${node.label}: ${node.value}`;
            return item;
        }
        const device = node.item;
        const current = node.current ? this.manager.current : undefined;
        const status = current?.status ?? device.status;
        const item = new vscode.TreeItem(device.host.replace(/\.local\.?$/i, ''),
            node.current ? vscode.TreeItemCollapsibleState.Expanded : vscode.TreeItemCollapsibleState.None);
        item.id = 'device:' + device.key + (node.current ? ':current' : '');
        if (current?.problem === 'auth') {
            item.description = t('password needed');
        } else if (current?.problem === 'unreachable') {
            item.description = t('not reachable');
        } else {
            item.description = describeListed({ ...device, status });
        }
        const s = status ? summarize(status) : undefined;
        if (node.current) {
            item.iconPath = new vscode.ThemeIcon(s?.severity === 'error' ? 'error' : 'pass-filled',
                new vscode.ThemeColor(s?.severity === 'error' ? 'errorForeground' : 'charts.green'));
        } else {
            item.iconPath = new vscode.ThemeIcon(s?.severity === 'error' ? 'error' : 'circle-large-outline');
        }
        const lines = [device.host];
        if (device.address && device.address !== device.host) {
            lines.push(device.address);
        }
        if (device.port !== DEFAULT_GDB_PORT) {
            lines.push(`GDB :${device.port}`);
        }
        if (device.manual) {
            lines.push(t('added by hand'));
        }
        item.tooltip = lines.join('\n');
        item.contextValue = 'device' + (node.current ? '.current' : '') + (device.manual ? '.manual' : '');
        if (!node.current) {
            item.command = { command: 'gdbEsp32.useDevice', title: t('Use This Debugger'), arguments: [node] };
        }
        return item;
    }
}

const USB_ACTIONS = ['gdbEsp32.flash', 'gdbEsp32.selectDebugFiles', 'gdbEsp32.selectSvdFile', 'gdbEsp32.reset', 'gdbEsp32.resetHalt', 'gdbEsp32.selectUsbTarget', 'gdbEsp32.openSettings'];
const JLINK_ACTIONS = ['gdbEsp32.flash', 'gdbEsp32.selectDebugFiles', 'gdbEsp32.selectSvdFile', 'gdbEsp32.reset', 'gdbEsp32.resetHalt', 'gdbEsp32.selectJlinkDevice', 'gdbEsp32.openSettings'];
/** Actions of the probes on this computer, not of a network debugger */
const PROBE_ONLY = ['gdbEsp32.selectUsbTarget', 'gdbEsp32.selectJlinkDevice'];

interface Action {
    command: string;
    label: string;
    icon: string;
    description?: () => string | undefined;
}

export class ActionsView implements vscode.TreeDataProvider<Action>, vscode.Disposable {
    private readonly emitter = new vscode.EventEmitter<Action | undefined>();
    readonly onDidChangeTreeData = this.emitter.event;
    private readonly listeners: vscode.Disposable[];

    constructor(private readonly manager: DeviceManager, private readonly lastFirmware: () => string | undefined) {
        this.listeners = [
            manager.onDidChange(() => this.emitter.fire(undefined)),
            vscode.workspace.onDidChangeConfiguration(e => {
                if (e.affectsConfiguration('launch')) {
                    this.emitter.fire(undefined);
                }
            }),
        ];
    }

    /** Made on each refresh: the labels follow the language setting */
    private actions(): Action[] {
        const lastFirmware = this.lastFirmware;
        return [
            {
                command: 'gdbEsp32.flash', label: t('Flash…'), icon: 'zap',
                description: () => {
                    const file = lastFirmware();
                    return file ? path.basename(file) : undefined;
                },
            },
            {
                command: 'gdbEsp32.selectDebugFiles', label: t('Debug files…'), icon: 'file-binary',
                description: () => describeDebugFiles(),
            },
            {
                command: 'gdbEsp32.selectSvdFile', label: t('SVD file…'), icon: 'circuit-board',
                description: () => describeSvd(),
            },
            { command: 'gdbEsp32.reset', label: t('Reset'), icon: 'debug-restart' },
            { command: 'gdbEsp32.resetHalt', label: t('Reset and halt'), icon: 'debug-pause' },
            {
                command: 'gdbEsp32.openRtt', label: t('Open RTT'), icon: 'terminal',
                description: () => this.manager.current?.status?.rtt?.found === false ? t('control block not found yet') : undefined,
            },
            {
                command: 'gdbEsp32.openUart', label: t('Open serial port'), icon: 'plug',
                description: () => {
                    const uart = this.manager.current?.status?.uart;
                    return uart ? (uart.enabled ? `${uart.baud ?? ''} ${uart.format ?? ''}`.trim() : t('disabled in the firmware')) : undefined;
                },
            },
            {
                command: 'gdbEsp32.analyzeFault', label: t('Fault analysis'), icon: 'bug',
                description: () => {
                    const status = this.manager.current?.status;
                    return status && summarize(status).severity === 'error' ? summarize(status).state : undefined;
                },
            },
            { command: 'gdbEsp32.openAdmin', label: t('Open admin page'), icon: 'globe' },
            {
                command: 'gdbEsp32.selectUsbTarget', label: t('OpenOCD target config…'), icon: 'settings-gear',
                description: () => config().get<string>('usb.target', '') || undefined,
            },
            {
                command: 'gdbEsp32.selectJlinkDevice', label: t('J-Link device…'), icon: 'settings-gear',
                description: () => config().get<string>('jlink.device', '') || undefined,
            },
            { command: 'gdbEsp32.openSettings', label: t('Settings'), icon: 'gear' },
        ];
    }

    refresh(): void {
        this.emitter.fire(undefined);
    }

    dispose(): void {
        this.listeners.forEach(l => l.dispose());
        this.emitter.dispose();
    }

    getChildren(node?: Action): Action[] {
        // Empty without a debugger: the view shows its welcome text
        if (node) {
            return [];
        }
        if (this.manager.transport === 'usb') {
            // OpenOCD runs for the moment it takes: flashing and resetting; RTT is in debug sessions
            return this.actions().filter(a => USB_ACTIONS.includes(a.command));
        }
        if (this.manager.transport === 'jlink') {
            // The same with a J-Link
            return this.actions().filter(a => JLINK_ACTIONS.includes(a.command));
        }
        return this.manager.current ? this.actions().filter(a => !PROBE_ONLY.includes(a.command)) : [];
    }

    getTreeItem(action: Action): vscode.TreeItem {
        const item = new vscode.TreeItem(action.label);
        item.iconPath = new vscode.ThemeIcon(action.icon,
            action.command === 'gdbEsp32.analyzeFault' && action.description?.() ? new vscode.ThemeColor('errorForeground') : undefined);
        item.description = action.description?.();
        item.command = { command: action.command, title: action.label };
        return item;
    }
}
