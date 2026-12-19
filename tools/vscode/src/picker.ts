/** Choosing a debugger: a QuickPick that fills in as the scan finds them */
import * as vscode from 'vscode';
import { DEFAULT_GDB_PORT, Device, DeviceManager, Discovered, parseDeviceRef } from './device';
import { describeListed, summarize } from './present';
import { t } from './util';

interface DeviceItem extends vscode.QuickPickItem {
    device?: Discovered;
    manualEntry?: boolean;
    usb?: boolean;
    jlink?: boolean;
}

export async function askAddress(manager: DeviceManager): Promise<Device | undefined> {
    const text = await vscode.window.showInputBox({
        title: t('Debugger address'),
        prompt: t('Host name or IP address, optionally with the GDB port: gdb-a1b2c3.local, 192.168.1.50, 192.168.1.50:3333'),
        placeHolder: 'gdb-a1b2c3.local',
        ignoreFocusOut: true,
        validateInput: value => value.trim() && !parseDeviceRef(value) ? t('Not a host name or address') : undefined,
    });
    const ref = text ? parseDeviceRef(text) : undefined;
    if (!ref) {
        return undefined;
    }
    await manager.addManual(ref);
    return manager.use(ref);
}

/**
 * Lets the user pick a debugger. auto: when the scan finds exactly one and
 * nothing else is listed, it is taken without asking. onUsb / onJlink:
 * offers USB (OpenOCD) / a J-Link too, and runs it when chosen.
 */
export function pickDevice(manager: DeviceManager,
    options: { auto?: boolean; onUsb?: () => Promise<void>; onJlink?: () => Promise<void> } = {}): Promise<Device | undefined> {
    return new Promise(resolve => {
        const pick = vscode.window.createQuickPick<DeviceItem>();
        pick.title = t('Select the debugger');
        pick.placeholder = t('Scanning the local network (mDNS)…');
        pick.matchOnDescription = true;
        pick.matchOnDetail = true;
        pick.busy = true;
        let touched = false;
        let done = false;

        const finish = (device: Device | undefined) => {
            if (!done) {
                done = true;
                pick.hide();
                resolve(device);
            }
        };
        const build = () => {
            const current = manager.transport === 'network' ? manager.current : undefined;
            const items: DeviceItem[] = [];
            const listed = [...manager.discovered.values()].sort((a, b) => a.host.localeCompare(b.host));
            for (const device of listed) {
                const isCurrent = current?.key === device.key;
                const s = device.status ? summarize(device.status) : undefined;
                items.push({
                    label: `${isCurrent ? '$(check)' : s?.severity === 'error' ? '$(error)' : s?.icon === 'lock' ? '$(lock)' : '$(radio-tower)'} ${device.host}`,
                    description: [device.address !== device.host ? device.address : '', device.port !== DEFAULT_GDB_PORT ? `GDB :${device.port}` : '',
                        device.manual ? t('added by hand') : ''].filter(Boolean).join('  '),
                    detail: describeListed(device) || (manager.scanning ? t('reading its status…') : ''),
                    device,
                });
            }
            if (current && !manager.discovered.has(current.key)) {
                items.unshift({ label: `$(check) ${current.host}`, description: t('in use'), device: { key: current.key, host: current.host, port: current.gdbPort, manual: false } });
            }
            items.push({ label: '', kind: vscode.QuickPickItemKind.Separator });
            items.push({ label: '$(edit) ' + t('Enter an address…'), manualEntry: true, alwaysShow: true });
            if (options.onUsb) {
                const usb = manager.transport === 'usb';
                items.push({
                    label: `${usb ? '$(check)' : '$(plug)'} ${t('USB (CMSIS-DAP, through OpenOCD)')}`,
                    detail: t('The debugger plugged into this computer by its native USB port (ESP32-S2 / S3 / S31); needs OpenOCD 0.12+'),
                    usb: true, alwaysShow: true,
                });
            }
            if (options.onJlink) {
                const jlink = manager.transport === 'jlink';
                items.push({
                    label: `${jlink ? '$(check)' : '$(debug-alt)'} ${t('J-Link (SEGGER)')}`,
                    detail: t('A SEGGER J-Link probe plugged into this computer; needs the J-Link Software Pack'),
                    jlink: true, alwaysShow: true,
                });
            }
            const active = pick.activeItems[0];
            pick.items = items;
            if (active?.device) {
                const again = items.find(i => i.device?.key === active.device!.key);
                if (again) {
                    pick.activeItems = [again];
                }
            }
        };
        build();
        const listener = manager.onDidChange(build);
        // Typing means the user is choosing (moving the active item does not count:
        // updating the list moves it too)
        pick.onDidChangeValue(() => {
            touched = true;
        });
        pick.onDidAccept(async () => {
            const item = pick.selectedItems[0];
            if (!item) {
                return;
            }
            if (item.usb || item.jlink) {
                done = true;
                pick.hide();
                await (item.usb ? options.onUsb : options.onJlink)?.();
                resolve(undefined);
                return;
            }
            if (item.manualEntry) {
                done = true;
                pick.hide();
                resolve(await askAddress(manager));
                return;
            }
            if (item.device) {
                finish(await manager.use({ host: item.device.host, port: item.device.port }));
            }
        });
        pick.onDidHide(() => {
            listener.dispose();
            pick.dispose();
            finish(undefined);
        });
        pick.show();
        manager.scan().then(found => {
            if (done) {
                return;
            }
            pick.busy = false;
            const scanned = found.filter(d => !d.manual);
            pick.placeholder = scanned.length ? t('Found {0} debugger(s)', scanned.length)
                : t('No debugger answered: is it on the same network? Enter its address instead.');
            build();
            if (options.auto && !touched && found.length === 1 && !found[0].manual) {
                const only = found[0];
                void manager.use({ host: only.host, port: only.port }).then(device => {
                    void vscode.window.showInformationMessage(t('Using the debugger {0}', device.host));
                    finish(device);
                });
            }
        }, () => {
            pick.busy = false;
        });
    });
}
