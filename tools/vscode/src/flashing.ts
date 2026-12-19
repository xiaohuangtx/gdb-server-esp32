/** Flashing and resetting from the editor, over the network, USB or a J-Link */
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import * as vscode from 'vscode';
import { Device, DeviceManager } from './device';
import { DebugSupport, sessionLoads } from './debug';
import { FaultSupport } from './fault';
import { Firmware } from './firmware';
import { FlashError, FlashProgress, FlashResult, checkReadable, decimalLooking, parseNumber, parseRanges, programFlash, unchangedSectors } from './core/flash';
import { HttpError } from './core/http';
import { ImageError, Segment, imageSize, loadImage, needsAddress, preferHex, toIntelHex } from './core/image';
import { JLINK_RESET, JLinkError, flashCommands, runCommander, startGdbServer as startJlinkServer } from './core/jlink';
import { OpenOcdError, startGdbServer } from './core/openocd';
import { RspClient, RspClosed } from './core/rsp';
import { JLinkSupport } from './jlink';
import { UsbSupport } from './usb';
import { config, errorMessage, formatBytes, projectFolder, t, warnDecimal } from './util';

/** Our GDB connection came up as a watcher: another client took control after the status check */
class GdbTaken extends Error {}

export class FlashSupport {
    fault: FaultSupport | undefined;
    private busy = false;

    constructor(private readonly manager: DeviceManager, private readonly firmware: Firmware, private readonly debug: DebugSupport,
        private readonly usb: UsbSupport, private readonly jlink: JLinkSupport, private readonly output: vscode.OutputChannel,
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
    private async chooseFile(options: { uri?: vscode.Uri; pick?: boolean }, folder: vscode.WorkspaceFolder | undefined): Promise<string | undefined> {
        let file: string | undefined;
        try {
            if (options.uri) {
                await this.firmware.remember(options.uri.fsPath);
                file = preferHex(options.uri.fsPath);
            } else {
                file = await this.firmware.choose(options.pick === true, folder);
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

    /** The image's segments (asking where a .bin goes) and the ranges to keep (those of the file's project) */
    private async prepare(file: string, flashStart: number | undefined, folder: vscode.WorkspaceFolder | undefined): Promise<{ segments: Segment[]; keep: Array<[number, number]> } | undefined> {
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
            // The file's project; a file outside the workspace: the project flashed (whose chip and transport these are)
            const project = vscode.workspace.getWorkspaceFolder(vscode.Uri.file(file)) ?? folder;
            const ranges = config(project).get<string[]>('flash.keepRanges', []);
            const keep = parseRanges(ranges);
            warnDecimal('flash.keepRanges', ranges.join(' '), decimalLooking(ranges.join(' ')));
            return { segments, keep };
        } catch (error) {
            void vscode.window.showErrorMessage(t('gdbEsp32.flash.keepRanges: {0}', errorMessage(error)));
            return undefined;
        }
    }

    private async flashNow(options: { uri?: vscode.Uri; pick?: boolean }): Promise<void> {
        // The project (multi-root): the file's from the explorer, else the active editor's; its settings
        const folder = projectFolder(options.uri);
        const transport = this.manager.transportIn(folder);
        if (transport === 'usb') {
            await this.flashUsb(options, folder);
            return;
        }
        if (transport === 'jlink') {
            await this.flashJlink(options, folder);
            return;
        }
        const device = await this.ensureDevice();
        if (!device) {
            return;
        }
        const file = await this.chooseFile(options, folder);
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
        const prepared = await this.prepare(file, status.target.flash_start, folder);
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
                const loads = sessionLoads(session.configuration);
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
                    check: t('checking…'), erase: t('erasing…'), write: t('writing {0}%', percent), program: t('programming…'),
                    verify: t('verifying…'), reset: t('resetting…'),
                }[p.phase];
                progress.report({ message, increment: Math.max(0, percent - reported) });
                reported = Math.max(reported, percent);
            };
            return work(onProgress, () => token.isCancellationRequested);
        });
    }

    /** local: over USB / J-Link (RTT is Cortex-Debug's there, in a debug session) */
    private flashed(name: string, total: number, result: FlashResult, extra = '', local = false): void {
        const seconds = (result.ms / 1000).toFixed(1);
        const text = t('Flashed {0} ({1}) in {2} s, verified, running.', name, formatBytes(total), seconds);
        const rtt = t('Open RTT');
        void (local ? vscode.window.showInformationMessage(text + extra)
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
    private async flashUsb(options: { uri?: vscode.Uri; pick?: boolean }, folder: vscode.WorkspaceFolder | undefined): Promise<void> {
        const command = await this.usb.ensureOpenOcd();
        const usbOptions = command && await this.usb.ensureOptions({}, folder);
        if (!command || !usbOptions) {
            return;
        }
        const file = await this.chooseFile(options, folder);
        const prepared = file && await this.prepare(file, undefined, folder);
        if (!file || !prepared) {
            return;
        }
        if (!await this.releaseProbe('usb')) {
            return;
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
        this.flashed(name, imageSize(prepared.segments), result, '', true);
    }

    /**
     * The probe free for flashing: a debug session of ours holding it is
     * stopped (or restarted, flashing again by itself). False: nothing more to do.
     */
    private async releaseProbe(transport: 'usb' | 'jlink'): Promise<boolean> {
        const session = this.debug.probeSession(transport);
        if (!session) {
            if (!this.debug.probeStarting(transport)) {
                return true;
            }
            // Its GDB server is about to open the probe: flashing now, one of the two could not
            const anyway = t('Flash Anyway');
            const choice = await vscode.window.showWarningMessage(transport === 'usb'
                ? t('A debug session with the USB debugger is starting: flash after it has started (it is stopped then), or stop it.')
                : t('A debug session with the J-Link is starting: flash after it has started (it is stopped then), or stop it.'), anyway);
            return choice === anyway;
        }
        // The session's GDB server holds the probe
        const loads = sessionLoads(session.configuration);
        const restart = t('Restart debugging (flashes again)');
        const stop = t('Stop debugging and flash');
        const choice = await vscode.window.showWarningMessage(transport === 'usb' ? t('The debug session is using the USB debugger.') : t('The debug session is using the J-Link.'),
            { modal: true, detail: loads ? t('Restarting the debug session loads the firmware again.') : undefined },
            ...(loads ? [restart, stop] : [stop]));
        if (choice === undefined) {
            return false;
        }
        const configuration = session.configuration;
        const folder = session.workspaceFolder;
        await vscode.debug.stopDebugging(session);
        // Its GDB server lets go of the probe
        await new Promise(resolve => setTimeout(resolve, 1500));
        if (choice === restart) {
            await vscode.debug.startDebugging(folder, configuration);
            return false;
        }
        return true;
    }

    /**
     * With a J-Link: SEGGER's GDB server checks the target (read protection)
     * and, would it tell the flash sectors, programs as over the network. It
     * does not (V9.64): Commander programs the image and compares each segment.
     */
    private async flashJlink(options: { uri?: vscode.Uri; pick?: boolean }, folder: vscode.WorkspaceFolder | undefined): Promise<void> {
        const tools = await this.jlink.ensureTools();
        const jlinkOptions = tools && await this.jlink.ensureOptions({}, folder);
        if (!tools || !jlinkOptions) {
            return;
        }
        const file = await this.chooseFile(options, folder);
        const prepared = file && await this.prepare(file, needsAddress(file) ? await this.jlink.flashStart(jlinkOptions.device) : undefined, folder);
        if (!file || !prepared) {
            return;
        }
        if (!await this.releaseProbe('jlink')) {
            return;
        }
        const name = path.basename(file);
        const { segments, keep } = prepared;
        let result: FlashResult;
        try {
            result = await this.withProgress(t('Flashing {0} over J-Link', name), async (onProgress, isCancelled) => {
                const start = Date.now();
                const total = imageSize(segments);
                onProgress({ phase: 'check', done: 0, total });
                const server = await startJlinkServer(tools, jlinkOptions);
                try {
                    const rsp = await RspClient.connect('127.0.0.1', server.port, { timeoutMs: 15000 });
                    try {
                        if ((await rsp.flashRegions()).length) {
                            return await programFlash(rsp, segments, { keep, reset: true, monitor: JLINK_RESET, onProgress, isCancelled });
                        }
                        await checkReadable(rsp, segments);
                    } finally {
                        // The GDB server ends with the connection (-singlerun)
                        await rsp.close();
                    }
                } finally {
                    await server.stop();
                }
                if (keep.length) {
                    throw new FlashError('keep-unchecked', 'no flash sectors to check gdbEsp32.flash.keepRanges against');
                }
                if (isCancelled()) {
                    throw new FlashError('cancelled', 'cancelled');
                }
                onProgress({ phase: 'program', done: 0, total });
                const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'gdbesp32-flash-'));
                try {
                    const hex = path.join(dir, 'image.hex');
                    fs.writeFileSync(hex, toIntelHex(segments));
                    const bins = segments.map((segment, i) => {
                        const bin = path.join(dir, `segment${i}.bin`);
                        fs.writeFileSync(bin, segment.data);
                        return { file: bin, addr: segment.addr };
                    });
                    await runCommander(tools, jlinkOptions, flashCommands(hex, bins), { timeoutMs: 300000 });
                } finally {
                    fs.rmSync(dir, { recursive: true, force: true });
                }
                onProgress({ phase: 'reset', done: total, total });
                return { bytes: total, ms: Date.now() - start, reset: true };
            });
        } catch (error) {
            await this.failed('jlink', error);
            return;
        }
        this.fault?.clear();
        this.flashed(name, imageSize(segments), result, '', true);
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

    private async failed(via: Device | 'usb' | 'jlink', error: unknown): Promise<void> {
        const logs = via === 'usb' ? t('Show OpenOCD output') : via === 'jlink' ? t('Show J-Link output') : t('Show the debugger log');
        const showLog = async () => {
            if (via === 'usb' || via === 'jlink') {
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
                case 'keep-unchecked':
                    void vscode.window.showErrorMessage(t('J-Link\'s GDB server does not tell the flash sectors, so the protected ranges (gdbEsp32.flash.keepRanges) cannot be checked: nothing was written. Clear the setting to flash over J-Link.'));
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
        if (error instanceof GdbTaken && typeof via !== 'string') {
            void vscode.window.showErrorMessage(t('Another GDB client connected to {0} just now: nothing was flashed. Try again.', via.shortName));
            return;
        }
        if (error instanceof JLinkError) {
            const choice = await vscode.window.showErrorMessage(t('Flashing failed: {0}', this.jlink.describe(error)), logs);
            if (choice === logs) {
                await showLog();
            }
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
                : via === 'jlink' ? t('The J-Link GDB Server closed the GDB connection.') : t('The debugger closed the GDB connection: its access control may not let this computer in, or another client took over.'));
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
        const folder = projectFolder();
        const transport = this.manager.transportIn(folder);
        if (transport === 'usb' || transport === 'jlink') {
            if (this.debug.probeSession(transport)) {
                await vscode.commands.executeCommand('cortex-debug.resetDevice');
            } else if (this.debug.probeStarting(transport)) {
                // Its GDB server is about to open the probe; the reset is the session's to do once it has
                void vscode.window.showWarningMessage(transport === 'usb' ? t('A debug session with the USB debugger is starting: reset after it has started.')
                    : t('A debug session with the J-Link is starting: reset after it has started.'));
            } else if (transport === 'usb') {
                await this.usb.reset(halt, folder);
            } else {
                await this.jlink.reset(halt, folder);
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
