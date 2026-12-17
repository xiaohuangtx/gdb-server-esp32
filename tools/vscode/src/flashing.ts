/** Flashing and resetting from the editor, over the network or USB */
import * as path from 'path';
import * as vscode from 'vscode';
import { Device, DeviceManager } from './device';
import { DebugSupport } from './debug';
import { FaultSupport } from './fault';
import { Firmware } from './firmware';
import { FlashError, FlashProgress, FlashResult, parseNumber, parseRanges, programFlash, unchangedSectors } from './core/flash';
import { HttpError } from './core/http';
import { ImageError, Segment, imageSize, loadImage, needsAddress, preferHex } from './core/image';
import { OpenOcdError, startGdbServer } from './core/openocd';
import { RspClient, RspClosed } from './core/rsp';
import { UsbSupport } from './usb';
import { config, errorMessage, formatBytes, t } from './util';

/** Our GDB connection came up as a watcher: another client took control after the status check */
class GdbTaken extends Error {}

export class FlashSupport {
    fault: FaultSupport | undefined;
    private busy = false;

    constructor(private readonly manager: DeviceManager, private readonly firmware: Firmware, private readonly debug: DebugSupport,
        private readonly usb: UsbSupport, private readonly output: vscode.OutputChannel,
        private readonly ensureDevice: () => Promise<Device | undefined>, private readonly onFirmwareChosen: () => void) {}

    /** Flashes a file (explorer), the configured firmware, or one the user picks (pick) */
    async flash(options: { uri?: vscode.Uri; pick?: boolean } = {}): Promise<void> {
        // A second one would take the GDB port over halfway through the first
        if (this.busy) {
            void vscode.window.showWarningMessage(t('Flashing is in progress already.'));
            return;
        }
        this.busy = true;
        try {
            await this.flashNow(options);
        } finally {
            this.busy = false;
        }
    }

    /** The file to flash: the one from the explorer, the configured one, or picked */
    private async chooseFile(options: { uri?: vscode.Uri; pick?: boolean }): Promise<string | undefined> {
        let file: string | undefined;
        try {
            if (options.uri) {
                await this.firmware.remember(options.uri.fsPath);
                file = preferHex(options.uri.fsPath);
            } else {
                file = await this.firmware.choose(options.pick === true);
            }
        } catch (error) {
            void vscode.window.showErrorMessage(errorMessage(error));
            return undefined;
        }
        if (file) {
            this.onFirmwareChosen();
        }
        return file;
    }

    /** The image's segments (asking where a .bin goes) and the ranges to keep */
    private async prepare(file: string, flashStart: number | undefined): Promise<{ segments: Segment[]; keep: Array<[number, number]> } | undefined> {
        let binAddress: number | undefined;
        if (needsAddress(file)) {
            const text = await vscode.window.showInputBox({
                title: t('Address of {0}', path.basename(file)),
                prompt: t('A .bin file has no address: where does it go? (the application may not start at the beginning of the flash)'),
                value: '0x' + (flashStart ?? 0x08000000).toString(16).toUpperCase().padStart(8, '0'),
                validateInput: value => {
                    try {
                        parseNumber(value);
                        return undefined;
                    } catch {
                        return t('Not a number');
                    }
                },
            });
            if (!text) {
                return undefined;
            }
            binAddress = parseNumber(text);
        }
        let segments: Segment[];
        try {
            segments = loadImage(file, binAddress);
        } catch (error) {
            void vscode.window.showErrorMessage(error instanceof ImageError ? error.message : t('Cannot read {0}: {1}', file, errorMessage(error)));
            return undefined;
        }
        try {
            return { segments, keep: parseRanges(config().get<string[]>('flash.keepRanges', [])) };
        } catch (error) {
            void vscode.window.showErrorMessage(t('gdbEsp32.flash.keepRanges: {0}', errorMessage(error)));
            return undefined;
        }
    }

    private async flashNow(options: { uri?: vscode.Uri; pick?: boolean }): Promise<void> {
        if (this.manager.transport === 'usb') {
            await this.flashUsb(options);
            return;
        }
        const device = await this.ensureDevice();
        if (!device) {
            return;
        }
        const file = await this.chooseFile(options);
        if (!file) {
            return;
        }
        let status;
        try {
            status = await this.manager.refreshStatus(device, true);
        } catch (error) {
            void vscode.window.showErrorMessage(t('Cannot flash through {0}: {1}', device.shortName, this.manager.describeError(error)));
            return;
        }
        if (!status) {
            return;
        }
        const prepared = await this.prepare(file, status.target.flash_start);
        if (!prepared) {
            return;
        }
        const { segments, keep } = prepared;
        if (status.target.external) {
            void vscode.window.showErrorMessage(t('The target is in use by {0} over CMSIS-DAP: end that session first', status.target.external_host || 'CMSIS-DAP'));
            return;
        }
        let takeover = false;
        if (status.gdb?.connected) {
            const session = this.debug.sessionFor(device);
            if (session) {
                // Restarting flashes only when the session loads (not attach, not "load": false)
                const commands = session.configuration.overrideLaunchCommands;
                const loads = session.configuration.request !== 'attach' && Array.isArray(commands) && commands.includes('load');
                const restart = t('Restart debugging (flashes again)');
                const stop = t('Stop debugging and flash');
                const choice = await vscode.window.showWarningMessage(t('The debug session is using {0}.', device.shortName),
                    { modal: true, detail: loads ? t('Restarting the debug session loads the firmware again (only the changed sectors).') : undefined },
                    ...(loads ? [restart, stop] : [stop]));
                if (choice === restart) {
                    const configuration = { ...session.configuration };
                    const folder = session.workspaceFolder;
                    await vscode.debug.stopDebugging(session);
                    await this.waitGdbFree(device);
                    // The address again: it may have changed since the session started (DHCP)
                    try {
                        await this.manager.address(device, true);
                        configuration.gdbTarget = await this.manager.gdbAddress(device);
                        configuration.gdbEsp32 = { ...configuration.gdbEsp32, address: device.address };
                    } catch {
                        // The old one, then
                    }
                    await vscode.debug.startDebugging(folder, configuration);
                    return;
                }
                if (choice !== stop) {
                    return;
                }
                await vscode.debug.stopDebugging(session);
                await this.waitGdbFree(device);
                takeover = true;
            } else {
                const go = t('Flash anyway');
                const choice = await vscode.window.showWarningMessage(
                    t('GDB on {0} is in use by {1}.', device.shortName, status.gdb.client || t('another client')),
                    { modal: true, detail: t('Flashing takes the target over: the other client is disconnected.') }, go);
                if (choice !== go) {
                    return;
                }
                takeover = true;
            }
        }
        await this.program(device, file, segments, keep, takeover);
    }

    private async waitGdbFree(device: Device): Promise<void> {
        for (let i = 0; i < 30; i++) {
            const status = await this.manager.refreshStatus(device).catch(() => undefined);
            if (status && !status.gdb?.connected) {
                return;
            }
            await new Promise(resolve => setTimeout(resolve, 200));
        }
    }

    /** A cancellable progress notification for programFlash() */
    private withProgress(title: string, work: (onProgress: (p: FlashProgress) => void, isCancelled: () => boolean) => Promise<FlashResult>): Thenable<FlashResult> {
        return vscode.window.withProgress({ location: vscode.ProgressLocation.Notification, title, cancellable: true }, (progress, token) => {
            let reported = 0;
            const onProgress = (p: FlashProgress) => {
                const percent = p.phase === 'write' ? Math.floor(p.done * 100 / Math.max(1, p.total)) : p.phase === 'check' || p.phase === 'erase' ? 0 : 100;
                const message = {
                    check: t('checking…'), erase: t('erasing…'), write: t('writing {0}%', percent),
                    verify: t('verifying…'), reset: t('resetting…'),
                }[p.phase];
                progress.report({ message, increment: Math.max(0, percent - reported) });
                reported = Math.max(reported, percent);
            };
            return work(onProgress, () => token.isCancellationRequested);
        });
    }

    private flashed(name: string, total: number, result: FlashResult, extra = ''): void {
        const seconds = (result.ms / 1000).toFixed(1);
        const text = t('Flashed {0} ({1}) in {2} s, verified, running.', name, formatBytes(total), seconds);
        const rtt = t('Open RTT');
        // RTT over USB is Cortex-Debug's, in a debug session
        void (this.manager.transport === 'usb' ? vscode.window.showInformationMessage(text + extra)
            : vscode.window.showInformationMessage(text + extra, rtt).then(choice => {
                if (choice === rtt) {
                    void vscode.commands.executeCommand('gdbEsp32.openRtt');
                }
            }));
    }

    /**
     * Over USB: OpenOCD (with the debugger as its probe) runs for the moment
     * it takes, as a GDB server: the same checks, programming and CRC check
     * as over the network, only not incremental
     */
    private async flashUsb(options: { uri?: vscode.Uri; pick?: boolean }): Promise<void> {
        const command = await this.usb.ensureOpenOcd();
        const usbOptions = command && await this.usb.ensureOptions();
        if (!command || !usbOptions) {
            return;
        }
        const file = await this.chooseFile(options);
        const prepared = file && await this.prepare(file, undefined);
        if (!file || !prepared) {
            return;
        }
        const session = this.debug.usbSession();
        if (session) {
            // OpenOCD of the session holds the probe
            const commands = session.configuration.overrideLaunchCommands;
            const loads = session.configuration.request !== 'attach' && Array.isArray(commands) && commands.includes('load');
            const restart = t('Restart debugging (flashes again)');
            const stop = t('Stop debugging and flash');
            const choice = await vscode.window.showWarningMessage(t('The debug session is using the USB debugger.'),
                { modal: true, detail: loads ? t('Restarting the debug session loads the firmware again.') : undefined },
                ...(loads ? [restart, stop] : [stop]));
            if (choice === undefined) {
                return;
            }
            const configuration = session.configuration;
            const folder = session.workspaceFolder;
            await vscode.debug.stopDebugging(session);
            // Its OpenOCD lets go of the probe
            await new Promise(resolve => setTimeout(resolve, 1500));
            if (choice === restart) {
                await vscode.debug.startDebugging(folder, configuration);
                return;
            }
        }
        const name = path.basename(file);
        let result: FlashResult;
        try {
            result = await this.withProgress(t('Flashing {0} over USB', name), async (onProgress, isCancelled) => {
                const server = await startGdbServer(command, usbOptions);
                try {
                    const rsp = await RspClient.connect('127.0.0.1', server.port, { timeoutMs: 15000 });
                    try {
                        return await programFlash(rsp, prepared.segments, { keep: prepared.keep, reset: true, onProgress, isCancelled });
                    } finally {
                        // OpenOCD exits by itself: the probe gets a proper disconnect
                        await rsp.monitor('shutdown', 3000).catch(() => undefined);
                        rsp.destroy();
                    }
                } finally {
                    await server.stop();
                }
            });
        } catch (error) {
            await this.failed('usb', error);
            return;
        }
        this.fault?.clear();
        this.flashed(name, imageSize(prepared.segments), result);
    }

    private async program(device: Device, file: string, segments: ReturnType<typeof loadImage>, keep: Array<[number, number]>,
        takeover: boolean): Promise<void> {
        const name = path.basename(file);
        const total = imageSize(segments);
        let result: FlashResult;
        try {
            result = await this.withProgress(t('Flashing {0} to {1}', name, device.shortName), async (onProgress, isCancelled) => {
                const address = await this.manager.address(device);
                const rsp = await RspClient.connect(address, device.gdbPort);
                try {
                    if (rsp.watcher && !takeover) {
                        // GDB was free a moment ago: someone connected meanwhile
                        throw new GdbTaken();
                    }
                    // Always reset: detaching lets the core run, and its PC is from the old firmware
                    return await programFlash(rsp, segments, { keep, reset: true, onProgress, isCancelled });
                } finally {
                    await rsp.close();
                }
            });
        } catch (error) {
            await this.failed(device, error);
            return;
        } finally {
            void this.manager.refreshStatus(device).catch(() => undefined);
        }
        this.fault?.clear();
        let skipped = '';
        try {
            const log = await this.manager.withAuth(device, http => http.request('GET', '/api/logs'), false);
            const unchanged = unchangedSectors(log.body.toString('utf8'));
            if (unchanged) {
                skipped = ' ' + t('({0} of {1} sectors unchanged, skipped)', unchanged.unchanged, unchanged.sectors);
            }
        } catch {
            // Without the count
        }
        this.flashed(name, total, result, skipped);
    }

    private async failed(via: Device | 'usb', error: unknown): Promise<void> {
        const logs = via === 'usb' ? t('Show OpenOCD output') : t('Show the debugger log');
        const showLog = async () => {
            if (via === 'usb') {
                this.output.show(true);
            } else {
                await this.showLog(via);
            }
        };
        const admin = t('Open admin page');
        if (error instanceof FlashError) {
            switch (error.code) {
                case 'cancelled':
                    void vscode.window.showWarningMessage(t('Flashing cancelled: the flash is incomplete, the target may not run until it is flashed again.'));
                    return;
                case 'no-driver': {
                    if (via === 'usb') {
                        void vscode.window.showErrorMessage(t('OpenOCD reports no flash for this target: is gdbEsp32.usb.target the config of this chip?'));
                        return;
                    }
                    const choice = await vscode.window.showErrorMessage(t('The target has no flash driver: upload the chip\'s FLM on the admin page (Flash algorithms).'), admin);
                    if (choice === admin) {
                        void vscode.commands.executeCommand('gdbEsp32.openAdmin', 'flm');
                    }
                    return;
                }
                case 'outside-flash':
                    void vscode.window.showErrorMessage(t('The image does not fit the flash: {0}', error.message));
                    return;
                case 'keep':
                    void vscode.window.showErrorMessage(t('The image would erase a protected range (gdbEsp32.flash.keepRanges, whole sectors): {0}. Nothing was written.', error.message));
                    return;
                case 'no-target':
                    void vscode.window.showErrorMessage(t('The target does not answer: check the wiring, power and common ground, or lower the SWD clock.'));
                    return;
                case 'read-protected':
                    void vscode.window.showErrorMessage(t('The flash cannot be read but the core can: the chip is most likely read-protected (RDP).'), {
                        modal: true,
                        detail: t('Removing read protection erases the whole chip (bootloader, parameters, calibration). It is not done automatically: if that is what you want, use "Remove read protection before programming" on the admin page\'s Program tab.'),
                    });
                    return;
                default: {
                    const choice = await vscode.window.showErrorMessage(t('Flashing failed: {0}', error.message), logs);
                    if (choice === logs) {
                        await showLog();
                    }
                    return;
                }
            }
        }
        if (error instanceof GdbTaken && via !== 'usb') {
            void vscode.window.showErrorMessage(t('Another GDB client connected to {0} just now: nothing was flashed. Try again.', via.shortName));
            return;
        }
        if (error instanceof OpenOcdError) {
            const choice = await vscode.window.showErrorMessage(t('Flashing failed: {0}', this.usb.describe(error)), logs);
            if (choice === logs) {
                await showLog();
            }
            return;
        }
        if (error instanceof RspClosed) {
            void vscode.window.showErrorMessage(via === 'usb' ? t('OpenOCD closed the GDB connection.')
                : t('The debugger closed the GDB connection: its access control may not let this computer in, or another client took over.'));
            return;
        }
        if (error instanceof HttpError) {
            void vscode.window.showErrorMessage(t('Flashing failed: {0}', error.message));
            return;
        }
        const choice = await vscode.window.showErrorMessage(t('Flashing failed: {0}', errorMessage(error)), logs);
        if (choice === logs) {
            await showLog();
        }
    }

    async showLog(device: Device): Promise<void> {
        try {
            const res = await this.manager.withAuth(device, http => http.request('GET', '/api/logs'));
            const lines = res.body.toString('utf8').split('\n');
            this.output.clear();
            this.output.appendLine(`# ${device.host} ${t('log (last 80 lines)')}`);
            this.output.appendLine(lines.slice(-80).join('\n'));
            this.output.show(true);
        } catch (error) {
            void vscode.window.showErrorMessage(this.manager.describeError(error));
        }
    }

    async reset(halt: boolean): Promise<void> {
        if (this.manager.transport === 'usb') {
            if (this.debug.usbSession()) {
                await vscode.commands.executeCommand('cortex-debug.resetDevice');
            } else {
                await this.usb.reset(halt);
            }
            return;
        }
        const device = await this.ensureDevice();
        if (!device) {
            return;
        }
        if (this.debug.sessionFor(device)) {
            // GDB holds the target: through the session (Cortex-Debug's reset)
            await vscode.commands.executeCommand('cortex-debug.resetDevice');
            return;
        }
        try {
            await this.manager.withAuth(device, http => http.post('/api/target/reset', { halt }));
            this.fault?.clear();
            vscode.window.setStatusBarMessage(halt ? t('{0}: target reset and halted', device.shortName) : t('{0}: target reset', device.shortName), 3000);
            void this.manager.refreshStatus(device).catch(() => undefined);
        } catch (error) {
            void vscode.window.showErrorMessage(t('Reset failed: {0}', this.manager.describeError(error)));
        }
    }
}
