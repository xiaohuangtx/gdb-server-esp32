/** How a device and its target are shown: status bar, tree, picker */
import * as vscode from 'vscode';
import { exceptionName } from './core/fault';
import { Device, DeviceStatus, Discovered } from './device';
import { formatBytes, lang, t } from './util';

export type Severity = 'ok' | 'warn' | 'error' | 'muted';

export interface TargetSummary {
    chip: string;       // "STM32F0", "Cortex-M4", ""
    state: string;      // "running", "HardFault"...
    severity: Severity;
    icon: string;       // codicon name
}

export function stateText(state: string): string {
    switch (state) {
        case 'running': return t('running');
        case 'halted': return t('halted');
        case 'sleeping': return t('sleeping');
        case 'lockup': return t('locked up');
        default: return t('unknown');
    }
}

export function summarize(status: DeviceStatus): TargetSummary {
    const target = status.target;
    const chip = target.flash || target.core || '';
    if (target.external) {
        return { chip, state: t('in use by {0}', target.external_host || 'CMSIS-DAP'), severity: 'warn', icon: 'lock' };
    }
    if ((target.fault ?? 0) !== 0 || target.fault_monitor === 'caught') {
        const name = target.fault ? exceptionName(target.fault, lang()) : t('fault');
        return { chip, state: name, severity: 'error', icon: 'error' };
    }
    if (target.attached) {
        return {
            chip, state: stateText(target.state),
            severity: target.state === 'lockup' ? 'error' : target.state === 'halted' ? 'warn' : 'ok',
            icon: target.state === 'halted' ? 'debug-pause' : 'radio-tower',
        };
    }
    if (target.released === 'idle') {
        return { chip, state: t('idle'), severity: 'ok', icon: 'radio-tower' };
    }
    if (target.released) {
        return { chip, state: t('released'), severity: 'muted', icon: 'radio-tower' };
    }
    return { chip: '', state: t('no target'), severity: target.error ? 'warn' : 'muted', icon: 'circle-slash' };
}

export function hex(n: number | undefined): string {
    return '0x' + ((n ?? 0) >>> 0).toString(16).toUpperCase().padStart(8, '0');
}

/** One line for a listed device: "STM32F0 · running · GDB in use by …" */
export function describeListed(item: Discovered): string {
    if (!item.status) {
        return item.note ?? '';
    }
    const s = summarize(item.status);
    const parts = [s.chip, s.state].filter(Boolean);
    if (item.status.gdb?.connected) {
        parts.push(t('GDB in use by {0}', item.status.gdb.client || t('another client')));
    }
    return parts.join(' · ');
}

/** Detail rows for the current device: [label, value, tooltip?] */
export function detailRows(device: Device): Array<[string, string, string?]> {
    const s = device.status;
    if (!s) {
        return [];
    }
    const rows: Array<[string, string, string?]> = [];
    const target = s.target;
    if (target.attached || target.core) {
        rows.push([t('Target'), [target.core, target.idcode ? `IDCODE ${hex(target.idcode)}` : ''].filter(Boolean).join(' · ')]);
    } else {
        rows.push([t('Target'), target.error || t('not connected')]);
    }
    if (target.flash) {
        rows.push([t('Flash'), `${target.flash} · ${formatBytes(target.flash_size ?? 0)} @ ${hex(target.flash_start)}`]);
    } else if (target.attached) {
        rows.push([t('Flash'), t('no flash driver (upload an FLM on the admin page)')]);
    }
    if (target.fault_monitor && target.fault_monitor !== 'off') {
        rows.push([t('Fault monitor'), faultMonitorText(target.fault_monitor)]);
    }
    if (s.swd?.clock_khz !== undefined) {
        rows.push(['SWD', s.swd.clock_khz ? `${s.swd.clock_khz} kHz` : t('fastest')]);
    }
    if (s.gdb) {
        const watchers = s.gdb.watchers ? ' · ' + t('{0} watching', s.gdb.watchers) : '';
        rows.push(['GDB', (s.gdb.connected ? t('connected: {0}', s.gdb.client || '?') : t('free')) + watchers]);
    }
    if (s.rtt) {
        rows.push(['RTT', s.rtt.found ? t('control block at {0}', hex(s.rtt.address)) : t('control block not found yet')]);
    }
    if (s.uart) {
        rows.push([t('Serial'), s.uart.enabled ? `${s.uart.baud ?? ''} ${s.uart.format ?? ''}`.trim() : t('disabled in the firmware')]);
    }
    const wifi = s.wifi;
    rows.push([t('Debugger'), [s.version, s.chip, wifi?.ip, wifi?.rssi !== undefined ? `${wifi.rssi} dBm` : ''].filter(Boolean).join(' · ')]);
    return rows;
}

/** headline: the first line, in bold (the status bar shows only an icon, this says what it means) */
export function tooltip(device: Device, headline?: string): vscode.MarkdownString {
    const md = new vscode.MarkdownString(undefined, true);
    if (headline) {
        md.appendMarkdown(`**${headline}**\n\n`);
    }
    md.appendMarkdown(headline ? device.host : `**${device.host}**`);
    if (device.address && device.address !== device.host) {
        md.appendMarkdown(` (${device.address})`);
    }
    md.appendMarkdown('\n\n');
    if (device.problem === 'auth') {
        md.appendMarkdown(t('Admin password needed: click to enter it.') + '\n\n');
    } else if (device.problem === 'unreachable') {
        md.appendMarkdown(t('Not reachable: {0}', device.problemText ?? '') + '\n\n');
    }
    const rows = detailRows(device);
    if (rows.length) {
        md.appendMarkdown('| | |\n|---|---|\n');
        for (const [label, value] of rows) {
            md.appendMarkdown(`| ${label} | ${value.replace(/\|/g, '\\|')} |\n`);
        }
    }
    md.appendMarkdown('\n' + t('Click to choose another debugger'));
    return md;
}

/** The debugger's fault monitor state, in the UI language */
function faultMonitorText(state: string): string {
    switch (state) {
        case 'armed': return t('watching');
        case 'caught': return t('caught a fault (core halted at it)');
        case 'gdb': return t('ended: GDB connected');
        case 'external': return t('ended: a CMSIS-DAP host took the target');
        case 'released': return t('ended: fault catch turned off');
        case 'lost': return t('ended: the target stopped answering');
        default: return state;
    }
}
