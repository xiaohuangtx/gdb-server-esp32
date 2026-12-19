import * as vscode from 'vscode';
import { DebugSupport } from './debug';
import { selectDebugFiles, selectSvdFile } from './debugFiles';
import { Device, DeviceManager, Discovered } from './device';
import { FaultSupport } from './fault';
import { Firmware } from './firmware';
import { FlashSupport } from './flashing';
import { JLinkSupport } from './jlink';
import { askAddress, pickDevice } from './picker';
import { StatusBar } from './statusBar';
import { Terminals } from './terminals';
import { UsbSupport } from './usb';
import { config, onDidChangeLanguage, projectFolder, t } from './util';
import { ActionsView, DevicesView } from './views';

/** For the tests: what activate() set up */
export interface Api {
    manager: DeviceManager;
    terminals: Terminals;
    fault: FaultSupport;
    statusBar: StatusBar;
    devicesView: DevicesView;
    actionsView: ActionsView;
}

export function activate(context: vscode.ExtensionContext): Api {
    const manager = new DeviceManager(context);
    const firmware = new Firmware(context);
    const terminals = new Terminals(manager);
    const output = vscode.window.createOutputChannel('GDB-ESP32');
    const usb = new UsbSupport(manager, output);
    const jlink = new JLinkSupport(manager, output, context.globalStorageUri);
    const debug = new DebugSupport(manager, terminals, usb, jlink);
    const devicesView = new DevicesView(manager);
    const actionsView = new ActionsView(manager, () => firmware.last());
    const statusBar = new StatusBar(manager);

    const ensureDevice = () => manager.ensureDevice(() => pickDevice(manager, { auto: true }));
    const flashing = new FlashSupport(manager, firmware, debug, usb, jlink, output, ensureDevice, () => actionsView.refresh());
    const fault = new FaultSupport(manager, firmware, halt => flashing.reset(halt));
    flashing.fault = fault;

    const devicesTree = vscode.window.createTreeView('gdbEsp32.devices', { treeDataProvider: devicesView, showCollapseAll: false });
    let scannedOnce = false;
    const scanIfEmpty = () => {
        if (devicesTree.visible && !scannedOnce && manager.discovered.size === 0) {
            scannedOnce = true;
            void manager.scan();
        }
    };
    context.subscriptions.push(
        manager, terminals, output, debug, devicesView, actionsView, fault, devicesTree, statusBar,
        vscode.window.registerTreeDataProvider('gdbEsp32.actions', actionsView),
        devicesTree.onDidChangeVisibility(scanIfEmpty),
        // gdbEsp32.language: what is shown switches at once
        onDidChangeLanguage(() => manager.changed()),
    );
    scanIfEmpty();

    /** The device a tree item stands for */
    const fromNode = (node: unknown): Discovered | undefined =>
        node && typeof node === 'object' && (node as any).kind === 'device' ? (node as any).item as Discovered : undefined;

    const withDevice = (run: (device: Device) => unknown) => async () => {
        const device = await ensureDevice();
        if (device) {
            await run(device);
        }
    };

    const register = (id: string, run: (...args: any[]) => unknown) =>
        context.subscriptions.push(vscode.commands.registerCommand(id, run));

    // USB: OpenOCD drives the debugger as a probe; the chip's target config is asked for once
    const useUsb = async () => {
        await manager.setTransport('usb');
        const folder = projectFolder();
        if (!usb.target(undefined, folder) && !await usb.pickTarget(folder)) {
            return;
        }
        // Not silent: whether the debugger is plugged in and can be opened
        await usb.checkProbe(folder);
    };
    // J-Link: SEGGER's tools drive it; the chip's device name is asked for once
    const useJlink = async () => {
        await manager.setTransport('jlink');
        const folder = projectFolder();
        if (!jlink.device(undefined, folder) && !await jlink.pickDevice(folder)) {
            return;
        }
        // Not silent: whether a J-Link is plugged in, which one is used
        await jlink.checkProbe(folder);
    };
    register('gdbEsp32.selectDevice', () => pickDevice(manager, { onUsb: useUsb, onJlink: useJlink }));
    register('gdbEsp32.useUsb', useUsb);
    register('gdbEsp32.selectUsbTarget', () => usb.pickTarget(projectFolder()));
    register('gdbEsp32.useJlink', useJlink);
    register('gdbEsp32.selectJlinkDevice', () => jlink.pickDevice(projectFolder()));
    register('gdbEsp32.scan', async () => {
        const found = await manager.scan();
        if (!found.some(d => !d.manual)) {
            const enter = t('Enter an address…');
            const choice = await vscode.window.showWarningMessage(
                t('No debugger answered the scan: is it powered and on the same network (no guest network or AP isolation)? A firewall may block mDNS (UDP 5353).'), enter);
            if (choice === enter) {
                await askAddress(manager);
            }
        }
    });
    register('gdbEsp32.addDevice', () => askAddress(manager));
    register('gdbEsp32.useDevice', async (node?: unknown) => {
        const item = fromNode(node);
        if (item) {
            await manager.use({ host: item.host, port: item.port });
        } else {
            await pickDevice(manager);
        }
    });
    register('gdbEsp32.removeDevice', async (node?: unknown) => {
        const item = fromNode(node);
        if (item) {
            await manager.removeManual(item.key);
        }
    });
    register('gdbEsp32.copyGdbTarget', async (node?: unknown) => {
        const item = fromNode(node);
        const device = item ? new Device(item.host, item.port) : await ensureDevice();
        if (device) {
            await vscode.env.clipboard.writeText(device.gdbTarget);
            vscode.window.setStatusBarMessage(t('Copied {0}', device.gdbTarget), 3000);
        }
    });
    // ${command:gdbEsp32.gdbTarget} in launch.json: "ip:port" of the debugger in use
    register('gdbEsp32.gdbTarget', async () => {
        const device = await ensureDevice();
        if (!device) {
            return undefined;
        }
        await manager.refreshStatus(device, true).catch(() => undefined);
        return manager.gdbAddress(device);
    });
    register('gdbEsp32.flash', (uri?: vscode.Uri) => flashing.flash({ uri: uri instanceof vscode.Uri ? uri : undefined }));
    register('gdbEsp32.flashFile', () => flashing.flash({ pick: true }));
    register('gdbEsp32.selectDebugFiles', () => selectDebugFiles());
    register('gdbEsp32.selectSvdFile', () => selectSvdFile());
    // The settings page with only this extension's settings
    register('gdbEsp32.openSettings', () => vscode.commands.executeCommand('workbench.action.openSettings', '@ext:xiaohuangtx.gdb-esp32'));
    register('gdbEsp32.reset', () => flashing.reset(false));
    register('gdbEsp32.resetHalt', () => flashing.reset(true));
    register('gdbEsp32.openRtt', withDevice(device => terminals.show('rtt', device)));
    register('gdbEsp32.openUart', withDevice(device => terminals.show('uart', device)));
    register('gdbEsp32.analyzeFault', withDevice(device => fault.analyze(device)));
    register('gdbEsp32.showLog', withDevice(device => flashing.showLog(device)));
    register('gdbEsp32.openAdmin', async (node?: unknown) => {
        const item = fromNode(node);
        const device = item ? new Device(item.host, item.port) : await ensureDevice();
        if (!device) {
            return;
        }
        const page = typeof node === 'string' ? node : '';
        let host = device.host;
        try {
            host = item?.address ?? await manager.address(device);
        } catch {
            // The name, for the browser to resolve
        }
        const port = manager.httpPort();
        const base = `http://${host.includes(':') ? `[${host}]` : host}${port === 80 ? '' : ':' + port}/`;
        await vscode.env.openExternal(vscode.Uri.parse(base + page));
    });
    register('gdbEsp32.setPassword', withDevice(async device => {
        const password = await vscode.window.showInputBox({
            title: t('Admin password of {0}', device.shortName),
            prompt: t('Kept in the system keychain. Empty: forget it.'),
            password: true,
            ignoreFocusOut: true,
        });
        if (password === undefined) {
            return;
        }
        await manager.setPassword(device.key, password || undefined);
        try {
            await manager.refreshStatus(device, true);
            if (password) {
                vscode.window.setStatusBarMessage(t('{0}: password accepted', device.shortName), 3000);
            }
        } catch (error) {
            void vscode.window.showErrorMessage(manager.describeError(error));
        }
    }));
    register('gdbEsp32.clearPassword', withDevice(async device => {
        await manager.setPassword(device.key, undefined);
        vscode.window.setStatusBarMessage(t('{0}: saved password forgotten', device.shortName), 3000);
    }));
    register('gdbEsp32.toggleTimestamps', () => {
        const pty = terminals.active();
        if (pty) {
            pty.toggleTimestamps();
        } else {
            const cfg = config();
            void cfg.update('terminal.timestamps', !cfg.get<boolean>('terminal.timestamps', false), vscode.ConfigurationTarget.Global);
        }
    });
    register('gdbEsp32.toggleHex', () => terminals.active()?.toggleHex());
    register('gdbEsp32.reconnectTerminal', () => terminals.active()?.reconnect());

    return { manager, terminals, fault, statusBar, devicesView, actionsView };
}

export function deactivate(): void {
    // Everything is in context.subscriptions
}
