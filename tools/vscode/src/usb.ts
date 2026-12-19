/**
 * USB: the debugger plugged in as a CMSIS-DAP probe, driven by OpenOCD on
 * this computer. Debugging goes through Cortex-Debug's own OpenOCD support;
 * flashing and resetting run OpenOCD for the moment they take.
 */
import * as fs from 'fs';
import * as path from 'path';
import * as vscode from 'vscode';
import {
    DEFAULT_VIDPID, OpenOcdCommand, OpenOcdError, UsbOptions, diagnose, findProbe, getVersion, runCommands,
    targetForFlashDriver, versionOk,
} from './core/openocd';
import { DeviceManager } from './device';
import { substitute } from './firmware';
import { config, saveProjectSetting, t, which } from './util';

export class UsbSupport {
    private checked = new Map<string, string>();  // OpenOCD path -> version found fine

    constructor(private readonly manager: DeviceManager, private readonly output: vscode.OutputChannel) {}

    /**
     * OpenOCD: gdbEsp32.usb.openocdPath, else Cortex-Debug's cortex-debug.openocdPath,
     * else the PATH. GDBESP32_FAKE_OPENOCD (tests): a Python script standing in for it.
     */
    command(): OpenOcdCommand | undefined {
        const fake = process.env.GDBESP32_FAKE_OPENOCD;
        if (fake) {
            return { path: process.env.PYTHON ?? (process.platform === 'win32' ? 'python' : 'python3'), prefixArgs: [fake] };
        }
        const own = config().get<string>('usb.openocdPath', '').trim();
        if (own) {
            return { path: substitute(own) };
        }
        const cortex = vscode.workspace.getConfiguration('cortex-debug').get<string>('openocdPath', '')?.trim();
        if (cortex) {
            return { path: substitute(cortex) };
        }
        const found = which('openocd');
        return found ? { path: found } : undefined;
    }

    /** The command when OpenOCD is there and new enough; says what is wrong otherwise */
    async ensureOpenOcd(): Promise<OpenOcdCommand | undefined> {
        const command = this.command();
        if (!command) {
            void vscode.window.showErrorMessage(t('OpenOCD not found: install it (0.12 or newer; on Windows the xPack OpenOCD), put its bin folder on the PATH or set gdbEsp32.usb.openocdPath.'));
            return undefined;
        }
        if (this.checked.has(command.path)) {
            return command;
        }
        const version = await getVersion(command);
        if (!version) {
            void vscode.window.showErrorMessage(t('{0} does not run as OpenOCD (no version): check gdbEsp32.usb.openocdPath.', command.path));
            return undefined;
        }
        if (!versionOk(version)) {
            void vscode.window.showErrorMessage(t('OpenOCD {0} is too old: 0.12 or newer is needed (the xPack OpenOCD, for example).', version));
            return undefined;
        }
        this.checked.set(command.path, version);
        return command;
    }

    version(command: OpenOcdCommand): string | undefined {
        return this.checked.get(command.path);
    }

    /** OpenOCD's scripts folder (for the list of targets), from where the executable is */
    scriptsDir(command: OpenOcdCommand | undefined): string | undefined {
        if (!command || command.prefixArgs) {
            return undefined;
        }
        const bin = path.dirname(command.path);
        for (const dir of [path.join(bin, '..', 'share', 'openocd', 'scripts'), path.join(bin, '..', 'openocd', 'scripts'),
            path.join(bin, '..', 'scripts'), '/usr/share/openocd/scripts', '/usr/local/share/openocd/scripts', '/opt/homebrew/share/openocd/scripts']) {
            if (fs.existsSync(path.join(dir, 'target'))) {
                return path.resolve(dir);
            }
        }
        return undefined;
    }

    /** The target config: the debug configuration's, else gdbEsp32.usb.target */
    target(fromConfig?: string, folder?: vscode.WorkspaceFolder): string | undefined {
        // An empty one in launch.json is not set: the setting's (else the picked one is never used)
        const value = fromConfig?.trim() || config(folder).get<string>('usb.target', '').trim();
        if (!value) {
            return undefined;
        }
        // A file of the project (relative to it) or one of OpenOCD's scripts ("target/x.cfg")
        const file = substitute(value, folder);
        return fs.existsSync(file) ? file : value;
    }

    /** folder: the debug configuration's (its settings) */
    options(overrides: { target?: string } = {}, folder?: vscode.WorkspaceFolder): UsbOptions | undefined {
        const target = this.target(overrides.target, folder);
        if (!target) {
            return undefined;
        }
        return { target, ...this.probeOptions(folder) };
    }

    /** The adapter options: which probe, its clock */
    probeOptions(folder?: vscode.WorkspaceFolder): Omit<UsbOptions, 'target'> {
        const cfg = config(folder);
        const set = cfg.inspect<number>('usb.speed');
        return {
            speed: cfg.get<number>('usb.speed', 4000),
            // Set by the user somewhere (else the default only fills in where the target config has none)
            speedSet: [set?.globalValue, set?.workspaceValue, set?.workspaceFolderValue].some(v => v !== undefined),
            vidpid: cfg.get<string>('usb.vidpid', DEFAULT_VIDPID).trim() || undefined,
            serial: cfg.get<string>('usb.serial', '').trim() || undefined,
            cputapid: cfg.get<string>('usb.cputapid', '').trim() || undefined,
        };
    }

    /** The options, asking for the target config when it is not set yet */
    async ensureOptions(overrides: { target?: string } = {}, folder?: vscode.WorkspaceFolder): Promise<UsbOptions | undefined> {
        if (!this.target(overrides.target, folder) && !await this.pickTarget(folder)) {
            return undefined;
        }
        return this.options(overrides, folder);
    }

    /**
     * Lets the user pick OpenOCD's target config (saved to the workspace's
     * gdbEsp32.usb.target: the chip belongs to the project). Suggests the one
     * for the chip the network side saw, if any.
     */
    async pickTarget(folder?: vscode.WorkspaceFolder): Promise<string | undefined> {
        const command = this.command();
        const dir = this.scriptsDir(command);
        const suggested = targetForFlashDriver(this.manager.current?.status?.target.flash);
        const current = config(folder).get<string>('usb.target', '');
        interface TargetItem extends vscode.QuickPickItem { value?: string; browse?: boolean; enter?: boolean }
        const items: TargetItem[] = [];
        if (dir) {
            const names = fs.readdirSync(path.join(dir, 'target')).filter(n => n.endsWith('.cfg')).sort();
            const first = (n: string) => (`target/${n}` === suggested ? 0 : /^stm32/.test(n) ? 1 : 2);
            names.sort((a, b) => first(a) - first(b) || a.localeCompare(b));
            for (const n of names) {
                const value = `target/${n}`;
                items.push({
                    label: n, value,
                    description: [value === suggested ? t('suggested: the chip the debugger saw') : '', value === current ? t('in use') : ''].filter(Boolean).join(' · '),
                });
            }
        }
        items.push({ label: '$(edit) ' + t('Enter a target config…'), enter: true, alwaysShow: true });
        items.push({ label: '$(folder-opened) ' + t('A config file of the project…'), browse: true, alwaysShow: true });
        const choice = await vscode.window.showQuickPick(items, {
            title: t('OpenOCD target config for USB'),
            placeHolder: dir ? t('By chip family, e.g. stm32f1x.cfg for STM32F103') : t('OpenOCD\'s scripts folder not found: enter the config'),
            matchOnDescription: true,
        });
        let value: string | undefined;
        if (choice?.value) {
            value = choice.value;
        } else if (choice?.enter) {
            value = (await vscode.window.showInputBox({
                title: t('OpenOCD target config for USB'),
                prompt: t('One of OpenOCD\'s (target/stm32f4x.cfg) or a file of the project'),
                value: current || suggested || 'target/',
            }))?.trim();
        } else if (choice?.browse) {
            const project = (folder ?? vscode.workspace.workspaceFolders?.[0])?.uri;
            const picked = await vscode.window.showOpenDialog({ canSelectMany: false, filters: { 'OpenOCD': ['cfg', 'tcl'] }, defaultUri: project });
            const file = picked?.[0]?.fsPath;
            const base = project?.fsPath;
            value = file && base && !path.relative(base, file).startsWith('..') ? '${workspaceFolder}/' + path.relative(base, file).replace(/\\/g, '/') : file;
        }
        if (!value) {
            return undefined;
        }
        await saveProjectSetting('usb.target', value, folder);
        return value;
    }

    /** A message for an OpenOCD failure, its output in the GDB-ESP32 output channel */
    describe(error: unknown): string {
        if (!(error instanceof OpenOcdError)) {
            return error instanceof Error ? error.message : String(error);
        }
        this.output.appendLine('# OpenOCD');
        this.output.appendLine(error.output.trim());
        const { code, line } = diagnose(error.output);
        switch (code) {
            case 'no-probe':
                return t('No USB debugger found: is the native USB port plugged in and USB CMSIS-DAP enabled in the firmware? Another VID:PID: set gdbEsp32.usb.vidpid. ({0})', line);
            case 'busy':
                return t('The USB debugger is in use by another program (Keil, pyOCD, another OpenOCD), or this user may not open it (Linux: udev rules). ({0})', line);
            case 'no-config':
                return t('OpenOCD cannot find the target config "{0}": choose it again (GDB-ESP32: Select OpenOCD Target Config).', config().get<string>('usb.target', ''));
            case 'no-target':
                return t('The target does not answer over SWD: check the wiring, power and common ground, lower gdbEsp32.usb.speed; a compatible chip may need gdbEsp32.usb.cputapid. ({0})', line);
            default:
                return t('OpenOCD failed: {0}', line || error.message);
        }
    }

    /**
     * After switching to USB: says whether the debugger is plugged in (and
     * can be opened), so that choosing it is never silent. Only opens the
     * probe: the target is not touched.
     */
    async checkProbe(folder?: vscode.WorkspaceFolder): Promise<void> {
        const command = await this.ensureOpenOcd();
        if (!command) {
            return;
        }
        try {
            const probe = await vscode.window.withProgress({ location: vscode.ProgressLocation.Window, title: t('Looking for the USB debugger…') },
                () => findProbe(command, this.probeOptions(folder)));
            const target = config(folder).get<string>('usb.target', '').trim();
            const name = probe.serial ? t('the USB debugger (S/N {0})', probe.serial) : t('the USB debugger');
            void vscode.window.showInformationMessage(target
                ? t('Using {0}, target config {1}.', name, path.basename(target))
                : t('Using {0}.', name));
        } catch (error) {
            const retry = t('Retry');
            const show = t('Show OpenOCD output');
            const choice = await vscode.window.showWarningMessage(this.describe(error), retry, show);
            if (choice === retry) {
                await this.checkProbe(folder);
            } else if (choice === show) {
                this.output.show(true);
            }
        }
    }

    async reset(halt: boolean, folder?: vscode.WorkspaceFolder): Promise<void> {
        const command = await this.ensureOpenOcd();
        const options = command && await this.ensureOptions({}, folder);
        if (!command || !options) {
            return;
        }
        try {
            await vscode.window.withProgress({ location: vscode.ProgressLocation.Window, title: t('Resetting over USB…') },
                () => runCommands(command, options, [halt ? 'reset halt' : 'reset run']));
            vscode.window.setStatusBarMessage(halt ? t('USB: target reset and halted') : t('USB: target reset'), 3000);
        } catch (error) {
            const show = t('Show OpenOCD output');
            const choice = await vscode.window.showErrorMessage(t('Reset failed: {0}', this.describe(error)), show);
            if (choice === show) {
                this.output.show(true);
            }
        }
    }
}
