import * as vscode from 'vscode';
import * as path from 'path';
import { DeviceManager } from './device';
import { launchConfigurations } from './firmware';
import { summarize, tooltip } from './present';
import { config, t } from './util';

/**
 * Left of the status bar: the debugger, its target and state; click to choose
 * another. Shown once a debugger is chosen, or where the workspace debugs
 * with gdb-esp32 / cortex-debug; other workspaces have the activity bar only.
 */
export class StatusBar implements vscode.Disposable {
    readonly item = vscode.window.createStatusBarItem('gdbEsp32.device', vscode.StatusBarAlignment.Left, 50);
    private readonly listeners: vscode.Disposable[];

    constructor(private readonly manager: DeviceManager) {
        this.item.name = 'GDB-ESP32';
        this.listeners = [
            manager.onDidChange(() => this.render()),
            vscode.workspace.onDidChangeConfiguration(e => {
                if (e.affectsConfiguration('launch')) {
                    this.render();
                }
            }),
        ];
        this.render();
    }

    dispose(): void {
        this.listeners.forEach(l => l.dispose());
        this.item.dispose();
    }

    private render(): void {
        const device = this.manager.current;
        this.item.backgroundColor = undefined;
        this.item.color = undefined;
        if (this.manager.transport === 'usb') {
            // No live status over USB: what OpenOCD will be told
            const target = config().get<string>('usb.target', '');
            const chip = target ? path.basename(target).replace(/\.cfg$/i, '') : t('no target config');
            this.item.text = `$(plug) USB · ${chip}`;
            const md = new vscode.MarkdownString(undefined, true);
            md.appendMarkdown(`**${t('USB (CMSIS-DAP, through OpenOCD)')}**\n\n`);
            md.appendMarkdown(`| | |\n|---|---|\n| ${t('Target config')} | ${target || '—'} |\n| SWD | ${config().get<number>('usb.speed', 4000)} kHz |\n\n`);
            md.appendMarkdown(t('Click to choose another debugger'));
            this.item.tooltip = md;
            this.item.command = 'gdbEsp32.selectDevice';
            this.item.show();
            return;
        }
        if (!device) {
            this.item.text = '$(radio-tower) GDB-ESP32';
            this.item.tooltip = t('Select the debugger');
            this.item.command = 'gdbEsp32.selectDevice';
            if (launchConfigurations().length) {
                this.item.show();
            } else {
                this.item.hide();
            }
            return;
        }
        this.item.show();
        this.item.tooltip = tooltip(device);
        this.item.command = 'gdbEsp32.selectDevice';
        const name = device.shortName;
        if (device.problem === 'auth') {
            this.item.text = `$(key) ${name} · ${t('password needed')}`;
            this.item.command = 'gdbEsp32.setPassword';
            this.item.backgroundColor = new vscode.ThemeColor('statusBarItem.warningBackground');
            return;
        }
        if (device.problem === 'unreachable') {
            this.item.text = `$(debug-disconnect) ${name}`;
            this.item.color = new vscode.ThemeColor('statusBarItem.offlineForeground');
            return;
        }
        if (!device.status) {
            // Used last on this computer, not connected in this workspace yet
            this.item.text = `$(radio-tower) ${name}`;
            return;
        }
        const s = summarize(device.status);
        this.item.text = `$(${s.icon}) ${[name, s.chip, s.state].filter(Boolean).join(' · ')}`;
        if (s.severity === 'error') {
            this.item.backgroundColor = new vscode.ThemeColor('statusBarItem.errorBackground');
            this.item.command = 'gdbEsp32.analyzeFault';
        } else if (s.icon === 'lock') {
            this.item.backgroundColor = new vscode.ThemeColor('statusBarItem.warningBackground');
        }
    }
}
