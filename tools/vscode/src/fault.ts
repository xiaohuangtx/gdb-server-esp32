/**
 * Fault analysis: asks the debugger (POST /api/fault), maps PC and LR to
 * source lines with addr2line, marks the line (Problems view) and shows the
 * report as Markdown beside the code.
 */
import { execFile } from 'child_process';
import * as fs from 'fs';
import * as path from 'path';
import * as vscode from 'vscode';
import { Device, DeviceManager } from './device';
import { Firmware } from './firmware';
import { FaultReport, SourceLocation, bestMatch, faultTitle, findingText, mainFinding, parseAddr2line, reportMarkdown } from './core/fault';
import { errorMessage, lang, projectFolder, t } from './util';

const SCHEME = 'gdb-esp32-fault';

/** arm-none-eabi-addr2line: the setting, Cortex-Debug's toolchain, the PATH */
function addr2lineTool(): string {
    const own = vscode.workspace.getConfiguration('gdbEsp32').get<string>('addr2linePath', '').trim();
    if (own) {
        return own;
    }
    const cortex = vscode.workspace.getConfiguration('cortex-debug');
    const prefix = cortex.get<string>('armToolchainPrefix', 'arm-none-eabi') || 'arm-none-eabi';
    const dir = cortex.get<string>('armToolchainPath', '');
    if (dir) {
        const tool = path.join(dir, `${prefix}-addr2line${process.platform === 'win32' ? '.exe' : ''}`);
        if (fs.existsSync(tool)) {
            return tool;
        }
    }
    return `${prefix}-addr2line`;
}

export function runAddr2line(elf: string, addresses: number[]): Promise<Array<{ func?: string; file: string; line: number } | undefined>> {
    return new Promise((resolve, reject) => {
        execFile(addr2lineTool(), ['-f', '-C', '-e', elf, ...addresses.map(a => '0x' + a.toString(16))], { timeout: 15000, windowsHide: true },
            (error, stdout) => {
                if (error) {
                    reject(error);
                } else {
                    resolve(parseAddr2line(stdout));
                }
            });
    });
}

export class FaultSupport implements vscode.Disposable, vscode.TextDocumentContentProvider {
    private readonly diagnostics = vscode.languages.createDiagnosticCollection('gdb-esp32');
    private readonly changeEmitter = new vscode.EventEmitter<vscode.Uri>();
    readonly onDidChange = this.changeEmitter.event;
    private markdown = '';
    private readonly disposables: vscode.Disposable[] = [];
    private readonly uri = vscode.Uri.from({ scheme: SCHEME, path: '/fault-report.md' });

    constructor(private readonly manager: DeviceManager, private readonly firmware: Firmware,
        private readonly reset: (halt: boolean) => Promise<void>) {
        this.disposables.push(
            vscode.workspace.registerTextDocumentContentProvider(SCHEME, this),
            manager.onFault(({ device }) => void this.notify(device)),
        );
    }

    dispose(): void {
        this.disposables.forEach(d => d.dispose());
        this.diagnostics.dispose();
        this.changeEmitter.dispose();
    }

    provideTextDocumentContent(): string {
        return this.markdown;
    }

    clear(): void {
        this.diagnostics.clear();
    }

    /** The target faulted: say so, with what the debugger found */
    private async notify(device: Device): Promise<void> {
        let report: FaultReport | null = null;
        try {
            report = (await this.manager.withAuth(device, http => http.get<{ report: FaultReport | null }>('/api/fault'), false)).report;
        } catch {
            // The notice without details
        }
        const exception = device.status?.target.fault;
        const title = report?.fault ? faultTitle(report, lang()) : (exception ? faultTitle({ fault: true, exception, lockup: false, findings: [] }, lang()) : t('fault'));
        const main = report?.fault ? mainFinding(report) : undefined;
        const text = main ? t('{0}: the target faulted ({1}): {2}', device.shortName, title, findingText(main, lang()))
            : t('{0}: the target faulted ({1})', device.shortName, title);
        const analyze = t('Analyze');
        const reset = t('Reset');
        const choice = await vscode.window.showErrorMessage(text, analyze, reset);
        if (choice === analyze) {
            if (report?.fault) {
                await this.show(device, report);
            } else {
                await this.analyze(device);
            }
        } else if (choice === reset) {
            await this.reset(false);
        }
    }

    /** Analyzes now; arms the background monitor when there is no fault */
    async analyze(device: Device): Promise<void> {
        let report: FaultReport | null;
        let monitor: string | undefined;
        try {
            const answer = await vscode.window.withProgress({ location: vscode.ProgressLocation.Window, title: t('Analyzing the target…') },
                () => this.manager.withAuth(device, http => http.post<{ report: FaultReport | null; monitor?: string }>('/api/fault', {}, 20000)));
            report = answer.report;
            monitor = answer.monitor;
        } catch (error) {
            void vscode.window.showErrorMessage(t('Fault analysis failed: {0}', this.manager.describeError(error)));
            return;
        }
        void this.manager.refreshStatus(device).catch(() => undefined);
        if (!report || !report.fault) {
            this.clear();
            const armed = monitor === 'armed';
            void vscode.window.showInformationMessage(armed
                ? t('The target is not in a fault handler. The background monitor is armed: the target halts where it faults, then analyze again.')
                : t('The target is not in a fault handler.'));
            return;
        }
        await this.show(device, report);
    }

    async show(device: Device, report: FaultReport): Promise<void> {
        const elf = await this.firmware.findElf();
        let pc: SourceLocation | undefined;
        let caller: SourceLocation | undefined;
        let note: string | undefined;
        const frame = report.frame;
        if (frame && elf) {
            // LR is the return address (after the call): 2 back is the call itself, as GDB shows it
            const lr = frame.lr;
            const hasCaller = lr >>> 28 !== 0xf && lr > 2;
            try {
                const found = await runAddr2line(elf, hasCaller ? [frame.pc, ((lr & ~1) >>> 0) - 2] : [frame.pc]);
                pc = await this.locate(found[0], elf);
                caller = hasCaller ? await this.locate(found[1], elf) : undefined;
                if (!pc && !caller) {
                    note = t('{0} has no line for these addresses: is it the firmware on the board (built with -g)?', path.basename(elf));
                }
            } catch (error) {
                note = t('addr2line failed ({0}): set gdbEsp32.addr2linePath or cortex-debug.armToolchainPath', errorMessage(error));
            }
        } else if (frame) {
            note = t('No ELF found for source lines: start a debug session or set gdbEsp32.firmware');
        }
        this.markdown = reportMarkdown(report, { lang: lang(), device: device.host, pc, caller, elf, note });
        this.changeEmitter.fire(this.uri);
        this.mark(report, pc, caller);
        if (pc?.uri) {
            const doc = await vscode.workspace.openTextDocument(vscode.Uri.file(pc.file));
            const line = Math.max(0, pc.line - 1);
            await vscode.window.showTextDocument(doc, { selection: new vscode.Range(line, 0, line, 0), preview: true });
        }
        await vscode.commands.executeCommand('markdown.showPreviewToSide', this.uri);
    }

    /**
     * A file addr2line named, found on this computer. A relative name is of
     * the build's directory: tried from the ELF's folder up to its project's;
     * else the file of that name whose path ends the most like it, the
     * nearest to the ELF among those (projects with several main.c)
     */
    private async locate(found: { func?: string; file: string; line: number } | undefined, elf: string): Promise<SourceLocation | undefined> {
        if (!found) {
            return undefined;
        }
        let file = found.file;
        if (!fs.existsSync(file)) {
            const parts = file.replace(/\\/g, '/').split('/').filter(p => p && p !== '.');
            const project = vscode.workspace.getWorkspaceFolder(vscode.Uri.file(elf)) ?? projectFolder();
            const bases: string[] = [];
            if (!path.isAbsolute(file) && !/^[a-zA-Z]:/.test(file)) {
                for (let dir = path.dirname(elf); ; dir = path.dirname(dir)) {
                    bases.push(dir);
                    const top = !project || path.relative(project.uri.fsPath, dir) === '' || path.relative(project.uri.fsPath, dir).startsWith('..');
                    if (top || path.dirname(dir) === dir) {
                        break;
                    }
                }
                for (const folder of [project, ...(vscode.workspace.workspaceFolders ?? [])]) {
                    if (folder && !bases.includes(folder.uri.fsPath)) {
                        bases.push(folder.uri.fsPath);
                    }
                }
            }
            const direct = bases.map(base => path.resolve(base, ...parts)).find(f => fs.existsSync(f));
            if (direct) {
                file = direct;
            } else if (parts.length) {
                const name = parts[parts.length - 1];
                const matches = (await vscode.workspace.findFiles(`**/${name}`, '**/{node_modules,.git}/**', 200)).map(u => u.fsPath);
                const best = bestMatch(matches, parts, path.dirname(elf));
                if (best) {
                    file = best;
                }
            }
        }
        const exists = fs.existsSync(file);
        return {
            file, line: found.line, func: found.func,
            uri: exists ? vscode.Uri.file(file).with({ fragment: `L${Math.max(1, found.line)}` }).toString() : undefined,
        };
    }

    private mark(report: FaultReport, pc: SourceLocation | undefined, caller: SourceLocation | undefined): void {
        this.diagnostics.clear();
        const main = mainFinding(report);
        const title = faultTitle(report, lang());
        const message = main ? `${title}: ${findingText(main, lang())}` : title;
        const entries = new Map<string, vscode.Diagnostic[]>();
        const add = (loc: SourceLocation, diagnostic: vscode.Diagnostic) => {
            const list = entries.get(loc.file) ?? [];
            list.push(diagnostic);
            entries.set(loc.file, list);
        };
        const range = (loc: SourceLocation) => new vscode.Range(Math.max(0, loc.line - 1), 0, Math.max(0, loc.line - 1), 1000);
        if (pc?.uri) {
            const d = new vscode.Diagnostic(range(pc), message, vscode.DiagnosticSeverity.Error);
            d.source = 'GDB-ESP32';
            if (caller?.uri) {
                d.relatedInformation = [new vscode.DiagnosticRelatedInformation(
                    new vscode.Location(vscode.Uri.file(caller.file), range(caller)), t('called from here'))];
            }
            add(pc, d);
        }
        if (caller?.uri) {
            const d = new vscode.Diagnostic(range(caller), t('{0} in the function called here ({1})', title, pc?.func ?? '?'), vscode.DiagnosticSeverity.Information);
            d.source = 'GDB-ESP32';
            add(caller, d);
        }
        for (const [file, list] of entries) {
            this.diagnostics.set(vscode.Uri.file(file), list);
        }
    }
}
