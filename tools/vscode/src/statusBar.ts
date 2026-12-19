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

    /**
     * Only an icon (the status bar is crowded); what it stands for is in the
     * tooltip, the state also in its color: red fault, yellow taken / password
     */
    private show(icon: string, headline: string, tooltipText?: vscode.MarkdownString | string): void {
        this.item.text = `$(${icon})`;
        this.item.tooltip = tooltipText ?? headline;
        this.item.accessibilityInformation = { label: `GDB-ESP32: ${headline}` };
        this.item.show();
    }

    private render(): void {
        const device = this.manager.current;
        this.item.backgroundColor = undefined;
        this.item.color = undefined;
        this.item.command = 'gdbEsp32.selectDevice';
        if (this.manager.transport === 'usb') {
            // No live status over USB: what OpenOCD will be told
            const target = config().get<string>('usb.target', '');
            const chip = target ? path.basename(target).replace(/\.cfg$/i, '') : t('no target config');
            const headline = `USB · ${chip}`;
            const md = new vscode.MarkdownString(undefined, true);
            md.appendMarkdown(`**${headline}**\n\n${t('USB (CMSIS-DAP, through OpenOCD)')}\n\n`);
            md.appendMarkdown(`| | |\n|---|---|\n| ${t('Target config')} | ${target || '—'} |\n| SWD | ${config().get<number>('usb.speed', 4000)} kHz |\n\n`);
            md.appendMarkdown(t('Click to choose another debugger'));
            this.show('plug', headline, md);
            return;
        }
        if (this.manager.transport === 'jlink') {
            // No live status with a J-Link either: what its tools will be told
            const chip = config().get<string>('jlink.device', '');
            const headline = `J-Link · ${chip || t('no device chosen')}`;
            const md = new vscode.MarkdownString(undefined, true);
            md.appendMarkdown(`**${headline}**\n\n${t('J-Link (SEGGER)')}\n\n`);
            md.appendMarkdown(`| | |\n|---|---|\n| ${t('Device')} | ${chip || '—'} |\n| SWD | ${config().get<number>('jlink.speed', 4000)} kHz |\n\n`);
            md.appendMarkdown(t('Click to choose another debugger'));
            this.show('debug-alt', headline, md);
            return;
        }
        if (!device) {
            this.show('radio-tower', t('Select the debugger'));
            if (!launchConfigurations().length) {
                this.item.hide();
            }
            return;
        }
        const name = device.shortName;
        if (device.problem === 'auth') {
            const headline = `${name} · ${t('password needed')}`;
            this.show('key', headline, tooltip(device, headline));
            this.item.command = 'gdbEsp32.setPassword';
            this.item.backgroundColor = new vscode.ThemeColor('statusBarItem.warningBackground');
            return;
        }
        if (device.problem === 'unreachable') {
            this.show('debug-disconnect', `${name} · ${t('not reachable')}`, tooltip(device, `${name} · ${t('not reachable')}`));
            this.item.color = new vscode.ThemeColor('statusBarItem.offlineForeground');
            return;
        }
        if (!device.status) {
            // Used last on this computer, not connected in this workspace yet
            this.show('radio-tower', name, tooltip(device, name));
            return;
        }
        const s = summarize(device.status);
        const headline = [name, s.chip, s.state].filter(Boolean).join(' · ');
        this.show(s.icon, headline, tooltip(device, headline));
        if (s.severity === 'error') {
            this.item.backgroundColor = new vscode.ThemeColor('statusBarItem.errorBackground');
            this.item.command = 'gdbEsp32.analyzeFault';
        } else if (s.icon === 'lock') {
            this.item.backgroundColor = new vscode.ThemeColor('statusBarItem.warningBackground');
        }
    }
}
