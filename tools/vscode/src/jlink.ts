/**
 * J-Link: a SEGGER J-Link probe, with SEGGER's tools on this computer.
 * Debugging goes through Cortex-Debug's own J-Link support (servertype
 * jlink); flashing and resetting run the GDB server / Commander for the
 * moment they take.
 */
import * as fs from 'fs';
import * as path from 'path';
import * as vscode from 'vscode';
import {
    GDB_SERVER_NAME, JLinkDevice, JLinkError, JLinkOptions, JLinkProbe, JLinkTools, defaultDirs, diagnose, exportDeviceList, getVersion,
    listProbes, resetCommands, runCommander, suggestPrefix, toolsIn, versionOk,
} from './core/jlink';
import { DeviceManager } from './device';
import { substitute } from './firmware';
import { config, saveProjectSetting, t, which } from './util';

/** A folder, or a file in it (one of the tools) */
function folderOf(setting: string): string {
    const value = substitute(setting);
    try {
        return fs.statSync(value).isFile() ? path.dirname(value) : value;
    } catch {
        return value;
    }
}

interface CachedDevice { v: string; n: string; c: string; s?: number }

export class JLinkSupport {
    private checked = new Map<string, string>();  // GDB server path -> version found fine
    private deviceList: { version: string; devices: Promise<JLinkDevice[]> } | undefined;

    constructor(private readonly manager: DeviceManager, private readonly output: vscode.OutputChannel,
        private readonly storage: vscode.Uri) {}

    /**
     * SEGGER's tools: gdbEsp32.jlink.path, else the folder of Cortex-Debug's
     * cortex-debug.JLinkGDBServerPath, else the PATH, else where SEGGER
     * installs them. GDBESP32_FAKE_JLINK (tests): a Python script standing in for both.
     */
    tools(): JLinkTools | undefined {
        const fake = process.env.GDBESP32_FAKE_JLINK;
        if (fake) {
            const py = process.env.PYTHON ?? (process.platform === 'win32' ? 'python' : 'python3');
            return { gdbServer: py, commander: py, gdbServerPrefix: [fake, 'gdbserver'], commanderPrefix: [fake, 'commander'] };
        }
        const own = config().get<string>('jlink.path', '').trim();
        if (own) {
            return toolsIn(folderOf(own));
        }
        const cortex = vscode.workspace.getConfiguration('cortex-debug').get<string>('JLinkGDBServerPath', '')?.trim();
        const onPath = which(GDB_SERVER_NAME.replace(/\.exe$/i, ''));
        for (const dir of [cortex ? folderOf(cortex) : '', onPath ? path.dirname(onPath) : '', ...defaultDirs()]) {
            const found = dir ? toolsIn(dir) : undefined;
            if (found) {
                return found;
            }
        }
        return undefined;
    }

    /** The tools when they are there and new enough; says what is wrong otherwise */
    async ensureTools(): Promise<JLinkTools | undefined> {
        const tools = this.tools();
        if (!tools) {
            void vscode.window.showErrorMessage(t('SEGGER\'s J-Link tools not found: install the J-Link Software and Documentation Pack (segger.com), or set gdbEsp32.jlink.path to its folder.'));
            return undefined;
        }
        if (this.checked.has(tools.gdbServer)) {
            return tools;
        }
        const version = await getVersion(tools);
        if (!version) {
            void vscode.window.showErrorMessage(t('{0} does not run as J-Link Commander (no version): check gdbEsp32.jlink.path.', tools.commander));
            return undefined;
        }
        if (!versionOk(version)) {
            void vscode.window.showErrorMessage(t('J-Link software V{0} is too old: V7 or newer is needed.', version));
            return undefined;
        }
        this.checked.set(tools.gdbServer, version);
        return tools;
    }

    /** The device name: the debug configuration's, else gdbEsp32.jlink.device */
    device(fromConfig?: string, folder?: vscode.WorkspaceFolder): string | undefined {
        // An empty one in launch.json is not set: the setting's (else the picked one is never used)
        return fromConfig?.trim() || config(folder).get<string>('jlink.device', '').trim() || undefined;
    }

    /** folder: the debug configuration's (its settings) */
    options(overrides: { device?: string } = {}, folder?: vscode.WorkspaceFolder): JLinkOptions | undefined {
        const device = this.device(overrides.device, folder);
        if (!device) {
            return undefined;
        }
        const cfg = config(folder);
        return {
            device,
            speed: cfg.get<number>('jlink.speed', 4000),
            serial: cfg.get<string>('jlink.serial', '').trim() || undefined,
        };
    }

    /** The options, asking for the device when it is not set yet */
    async ensureOptions(overrides: { device?: string } = {}, folder?: vscode.WorkspaceFolder): Promise<JLinkOptions | undefined> {
        if (!this.device(overrides.device, folder) && !await this.pickDevice(folder)) {
            return undefined;
        }
        return this.options(overrides, folder);
    }

    /** J-Link's device list (Cortex-M), cached per J-Link version: Commander takes a few seconds to export it */
    private async devices(tools: JLinkTools): Promise<JLinkDevice[]> {
        const version = this.checked.get(tools.gdbServer) ?? 'unknown';
        if (this.deviceList?.version !== version) {
            const file = vscode.Uri.joinPath(this.storage, `jlink-devices-${version.replace(/[^\w.]/g, '_')}.json`);
            const devices = (async () => {
                try {
                    const cached = JSON.parse(fs.readFileSync(file.fsPath, 'utf8')) as CachedDevice[];
                    return cached.map(d => ({ vendor: d.v, name: d.n, core: d.c, flashStart: d.s }));
                } catch {
                    // Not exported yet
                }
                const list = await exportDeviceList(tools);
                try {
                    fs.mkdirSync(this.storage.fsPath, { recursive: true });
                    fs.writeFileSync(file.fsPath, JSON.stringify(list.map(d => ({ v: d.vendor, n: d.name, c: d.core, s: d.flashStart }))));
                } catch {
                    // Exported again next time
                }
                return list;
            })();
            this.deviceList = { version, devices };
            devices.catch(() => {
                this.deviceList = undefined;
            });
        }
        return this.deviceList.devices;
    }

    /** Where the device's flash starts (for a .bin), if J-Link's list says */
    async flashStart(device: string): Promise<number | undefined> {
        const tools = this.tools();
        if (!tools) {
            return undefined;
        }
        try {
            const name = device.toLowerCase();
            return (await this.devices(tools)).find(d => d.name.toLowerCase() === name)?.flashStart;
        } catch {
            return undefined;
        }
    }

    /**
     * Lets the user pick the device from J-Link's list (saved to the
     * workspace's gdbEsp32.jlink.device: the chip belongs to the project).
     * Puts the family the network side saw first, if any.
     */
    async pickDevice(folder?: vscode.WorkspaceFolder): Promise<string | undefined> {
        const current = config(folder).get<string>('jlink.device', '');
        interface DeviceItem extends vscode.QuickPickItem { value?: string; enter?: boolean }
        const enterItem: DeviceItem = { label: '$(edit) ' + t('Enter a device name…'), enter: true, alwaysShow: true };
        let list: JLinkDevice[] = [];
        const tools = await this.ensureTools();
        if (tools) {
            try {
                list = await vscode.window.withProgress({ location: vscode.ProgressLocation.Notification, title: t('Reading J-Link\'s device list…') },
                    () => this.devices(tools));
            } catch (error) {
                void vscode.window.showWarningMessage(t('J-Link\'s device list could not be read: {0}', this.describe(error)));
            }
        }
        const prefix = suggestPrefix(this.manager.current?.status?.target.flash);
        const rank = (d: JLinkDevice) => (d.name === current ? 0 : prefix && d.name.toUpperCase().startsWith(prefix) ? 1 : 2);
        const sorted = [...list].sort((a, b) => rank(a) - rank(b) || a.name.localeCompare(b.name));
        const items: DeviceItem[] = sorted.map(d => ({
            label: d.name, value: d.name,
            description: [d.vendor, d.core, d.name === current ? t('in use') : rank(d) === 1 ? t('suggested: the chip the debugger saw') : ''].filter(Boolean).join(' · '),
        }));
        items.push(enterItem);
        const choice = await vscode.window.showQuickPick(items, {
            title: t('J-Link device'),
            placeHolder: list.length ? t('The exact part number, e.g. STM32F407VG') : t('Enter the device name J-Link knows the chip by'),
            matchOnDescription: true,
        });
        let value: string | undefined;
        if (choice?.value) {
            value = choice.value;
        } else if (choice?.enter) {
            value = (await vscode.window.showInputBox({
                title: t('J-Link device'),
                prompt: t('The device name as J-Link knows it (J-Link Commander: "device ?" lists them)'),
                value: current || prefix || '',
            }))?.trim();
        }
        if (!value) {
            return undefined;
        }
        await saveProjectSetting('jlink.device', value, folder);
        return value;
    }

    /** A message for a J-Link failure, the tool's output in the GDB-ESP32 output channel */
    describe(error: unknown): string {
        if (!(error instanceof JLinkError)) {
            return error instanceof Error ? error.message : String(error);
        }
        this.output.appendLine('# J-Link');
        this.output.appendLine(error.output.trim());
        const { code, line } = diagnose(error.output);
        switch (code) {
            case 'no-probe':
                return t('No J-Link found: is it plugged in and not in use by another program (J-Flash, Ozone, Keil)? Several plugged in: set gdbEsp32.jlink.serial. ({0})', line);
            case 'unknown-device':
                return t('J-Link does not know the device "{0}": choose it again (GDB-ESP32: Select J-Link Device).', config().get<string>('jlink.device', ''));
            case 'no-target':
                return t('The target does not answer over SWD: check the wiring, power and common ground, or lower gdbEsp32.jlink.speed. ({0})', line);
            default:
                return t('J-Link failed: {0}', line || error.message);
        }
    }

    /**
     * After switching to J-Link: says whether one is plugged in (and which
     * one is used), so that choosing it is never silent. Several plugged in,
     * or the one of gdbEsp32.jlink.serial missing: the user picks one.
     */
    async checkProbe(folder?: vscode.WorkspaceFolder): Promise<void> {
        const tools = await this.ensureTools();
        if (!tools) {
            return;
        }
        let probes: JLinkProbe[];
        try {
            probes = await vscode.window.withProgress({ location: vscode.ProgressLocation.Window, title: t('Looking for the J-Link…') },
                () => listProbes(tools));
        } catch (error) {
            void vscode.window.showWarningMessage(t('Cannot list the J-Links: {0}', this.describe(error)));
            return;
        }
        if (probes.length === 0) {
            const retry = t('Retry');
            const choice = await vscode.window.showWarningMessage(
                t('No J-Link is plugged in: plug it in by USB (its driver comes with the J-Link Software Pack) and retry.'), retry);
            if (choice === retry) {
                await this.checkProbe(folder);
            }
            return;
        }
        const serial = config().get<string>('jlink.serial', '').trim();
        let probe = serial ? probes.find(p => p.serial === serial) : probes.length === 1 ? probes[0] : undefined;
        if (!probe) {
            const items = probes.map(p => ({ label: p.product, description: `S/N ${p.serial}`, probe: p }));
            const picked = await vscode.window.showQuickPick(items, {
                title: t('Which J-Link?'),
                placeHolder: serial ? t('The J-Link of gdbEsp32.jlink.serial ({0}) is not plugged in', serial) : t('Several J-Links are plugged in'),
            });
            if (!picked) {
                return;
            }
            probe = picked.probe;
            // The probe belongs to this computer, not to the project
            await config().update('jlink.serial', probes.length > 1 ? probe.serial : undefined, vscode.ConfigurationTarget.Global);
        }
        const device = this.device(undefined, folder);
        void vscode.window.showInformationMessage(device
            ? t('Using {0} (S/N {1}) for {2}.', probe.product, probe.serial, device)
            : t('Using {0} (S/N {1}).', probe.product, probe.serial));
    }

    async reset(halt: boolean, folder?: vscode.WorkspaceFolder): Promise<void> {
        const tools = await this.ensureTools();
        const options = tools && await this.ensureOptions({}, folder);
        if (!tools || !options) {
            return;
        }
        try {
            await vscode.window.withProgress({ location: vscode.ProgressLocation.Window, title: t('Resetting over J-Link…') },
                () => runCommander(tools, options, resetCommands(halt)));
            vscode.window.setStatusBarMessage(halt ? t('J-Link: target reset and halted') : t('J-Link: target reset'), 3000);
        } catch (error) {
            const show = t('Show J-Link output');
            const choice = await vscode.window.showErrorMessage(t('Reset failed: {0}', this.describe(error)), show);
            if (choice === show) {
                this.output.show(true);
            }
        }
    }
}
