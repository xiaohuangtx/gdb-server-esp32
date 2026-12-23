/** Which firmware file to flash, and which ELF has the symbols */
import * as fs from 'fs';
import * as path from 'path';
import * as vscode from 'vscode';
import { ELF_EXTENSIONS, elfOf, preferHex } from './core/image';
import { config, projectFolder, t } from './util';

const LAST_FIRMWARE = 'gdbEsp32.lastFirmware';
const PATTERN = '**/*.{hex,ihex,elf,axf,out,bin}';
const EXCLUDE = '**/{node_modules,.git,.vscode-test,CMakeFiles}/**';

/** The current project (multi-root: the active editor's folder) */
function folder(): vscode.WorkspaceFolder | undefined {
    return projectFolder();
}

/**
 * ${workspaceFolder} and friends in a path from settings or launch.json.
 * Others (${command:…}, ${input:…}, ${cwd}…) stay: see hasVariables
 */
export function substitute(value: string, base?: vscode.WorkspaceFolder): string {
    const root = (base ?? folder())?.uri.fsPath ?? '';
    // Multi-root: ${workspaceFolder:name}, a folder by its name (left as it is when there is none)
    const named = (name: string) => vscode.workspace.workspaceFolders?.find(f => f.name === name)?.uri.fsPath;
    let out = value
        .replace(/\$\{workspaceFolder\}|\$\{workspaceRoot\}/g, root)
        .replace(/\$\{workspaceFolderBasename\}/g, path.basename(root))
        .replace(/\$\{workspaceFolder:([^}]+)\}/g, (whole, name: string) => named(name) ?? whole)
        .replace(/\$\{workspaceFolderBasename:([^}]+)\}/g, (whole, name: string) => {
            const dir = named(name);
            return dir ? path.basename(dir) : whole;
        })
        .replace(/\$\{userHome\}/g, process.env.USERPROFILE ?? process.env.HOME ?? '')
        .replace(/\$\{env:([^}]+)\}/g, (_, name: string) => process.env[name] ?? '')
        .replace(/\$\{config:([^}]+)\}/g, (whole, key: string) => {
            const setting = vscode.workspace.getConfiguration(undefined, base ?? folder()).get(key);
            return typeof setting === 'string' || typeof setting === 'number' ? String(setting) : whole;
        })
        .replace(/\$\{pathSeparator\}|\$\{\/\}/g, path.sep);
    if (hasVariables(out)) {
        return out;  // Not a path yet: VS Code resolves the rest
    }
    if (out && !path.isAbsolute(out) && root) {
        out = path.join(root, out);
    }
    return out;
}

/** Whether a path still has variables substitute does not know (${command:…}, ${input:…}, ${cwd}…) */
export function hasVariables(value: string): boolean {
    return /\$\{[^}]*\}/.test(value);
}

/** This workspace's gdb-esp32 / cortex-debug launch configurations, with their folder */
export function launchConfigurations(): Array<{ config: any; folder: vscode.WorkspaceFolder }> {
    const out: Array<{ config: any; folder: vscode.WorkspaceFolder }> = [];
    for (const folder of vscode.workspace.workspaceFolders ?? []) {
        const configs = vscode.workspace.getConfiguration('launch', folder).get<any[]>('configurations', []);
        for (const config of configs) {
            if (config?.type === 'gdb-esp32' || config?.type === 'cortex-debug') {
                out.push({ config, folder });
            }
        }
    }
    return out;
}

/** The executables of those configurations that exist */
export function launchExecutables(): string[] {
    const out: string[] = [];
    for (const { config, folder } of launchConfigurations()) {
        if (typeof config.executable === 'string' && !config.executable.includes('${command:')) {
            const file = substitute(config.executable, folder);
            if (fs.existsSync(file) && !out.includes(file)) {
                out.push(file);
            }
        }
    }
    return out;
}

/**
 * What the launch configurations program, in order: a gdb-esp32 one's
 * loadFile, else its executable, as GDB loads them before debugging (exact);
 * a cortex-debug one's executable (its hex used instead when as new)
 */
export function launchFirmware(project?: vscode.WorkspaceFolder): Array<{ file: string; exact: boolean }> {
    const out: Array<{ file: string; exact: boolean }> = [];
    // Multi-root: the project's configurations first
    const configurations = launchConfigurations();
    const ordered = project ? [...configurations.filter(c => c.folder === project), ...configurations.filter(c => c.folder !== project)] : configurations;
    for (const { config, folder } of ordered) {
        const ours = config.type === 'gdb-esp32';
        const loadFile = ours && typeof config.loadFile === 'string' ? config.loadFile.trim() : '';
        const value = loadFile || (typeof config.executable === 'string' ? config.executable.trim() : '');
        if (!value || value.includes('${command:')) {
            continue;
        }
        const file = substitute(value, folder);
        if (fs.existsSync(file) && !out.some(f => f.file === file)) {
            out.push({ file, exact: ours });
        }
    }
    return out;
}

export class Firmware {
    constructor(private readonly context: vscode.ExtensionContext) {}

    last(): string | undefined {
        return this.context.workspaceState.get<string>(LAST_FIRMWARE);
    }

    async remember(file: string): Promise<void> {
        await this.context.workspaceState.update(LAST_FIRMWARE, file);
    }

    /**
     * The configured firmware: gdbEsp32.firmware (a path or a glob, newest
     * match). Throws when it is set but there is no such file: something else
     * must not be flashed instead without a word.
     */
    private async configured(project?: vscode.WorkspaceFolder): Promise<string | undefined> {
        const value = config(project).get<string>('firmware', '').trim();
        if (!value) {
            return undefined;
        }
        const missing = (file: string) => new Error(t('gdbEsp32.firmware points to {0}, which does not exist (not built yet?)', file));
        // A glob from the first part with a wildcard on; the "{" of a variable (${workspaceFolder}) is none
        const parts = value.split(/[\\/]/);
        const wild = parts.findIndex(part => /[*?{[]/.test(part.replace(/\$\{[^}]*\}/g, '')));
        if (wild >= 0) {
            const base = wild > 0 ? substitute(parts.slice(0, wild).join('/') + '/', project) : (project ?? folder())?.uri.fsPath;
            if (!base) {
                return undefined;
            }
            const files = await vscode.workspace.findFiles(new vscode.RelativePattern(vscode.Uri.file(base), parts.slice(wild).join('/')), EXCLUDE, 50);
            const file = newest(files.map(f => f.fsPath));
            if (!file) {
                throw missing(value);
            }
            return file;
        }
        const file = substitute(value, project);
        if (!fs.existsSync(file)) {
            throw missing(file);
        }
        return file;
    }

    /**
     * The file to flash: the setting, else the launch configuration's
     * (loadFile or executable), else the user picks among the newest images
     * in the workspace. An ELF becomes the hex built with it when there is
     * one, unless a gdb-esp32 configuration names it.
     */
    /** project (multi-root): whose gdbEsp32.firmware and launch configurations come first */
    async choose(ask: boolean, project?: vscode.WorkspaceFolder): Promise<string | undefined> {
        let file: string | undefined;
        let exact = false;
        if (!ask) {
            file = await this.configured(project);
            if (!file) {
                const launch = launchFirmware(project)[0];
                file = launch?.file;
                exact = launch?.exact ?? false;
            }
        }
        if (!file) {
            file = await this.pick();
        }
        if (!file) {
            return undefined;
        }
        await this.remember(file);
        // A gdb-esp32 configuration says what to program: its loadFile, or the ELF itself
        return exact ? file : preferHex(file);
    }

    async pick(): Promise<string | undefined> {
        const found = await vscode.workspace.findFiles(PATTERN, EXCLUDE, 500);
        const files = found.map(f => f.fsPath).filter(f => !/[\\/](CMakeFiles|\.git)[\\/]/.test(f));
        const stats = new Map<string, number>();
        for (const f of files) {
            try {
                stats.set(f, fs.statSync(f).mtimeMs);
            } catch {
                // Gone meanwhile
            }
        }
        const sorted = [...stats.keys()].sort((a, b) => stats.get(b)! - stats.get(a)!).slice(0, 30);
        const last = this.last();
        if (last && sorted.includes(last)) {
            sorted.splice(sorted.indexOf(last), 1);
            sorted.unshift(last);
        }
        const base = folder()?.uri.fsPath;
        interface FileItem extends vscode.QuickPickItem { file?: string; browse?: boolean }
        const items: FileItem[] = sorted.map(f => ({
            label: path.basename(f),
            description: base ? path.relative(base, path.dirname(f)) || '.' : path.dirname(f),
            detail: new Date(stats.get(f)!).toLocaleString() + (f === last ? ' · ' + t('used last') : ''),
            file: f,
        }));
        items.push({ label: '$(folder-opened) ' + t('Browse…'), browse: true, alwaysShow: true });
        const choice = await vscode.window.showQuickPick(items, {
            title: t('Firmware to flash'),
            placeHolder: t('Newest first. Set gdbEsp32.firmware to skip this question.'),
            matchOnDescription: true,
        });
        if (!choice) {
            return undefined;
        }
        if (choice.browse) {
            const picked = await vscode.window.showOpenDialog({
                canSelectMany: false,
                filters: { [t('Firmware')]: ['hex', 'ihex', 'elf', 'axf', 'out', 'bin'], [t('All files')]: ['*'] },
                defaultUri: folder()?.uri,
            });
            return picked?.[0]?.fsPath;
        }
        return choice.file;
    }

    /**
     * The ELF for source lines: the running debug session's, the launch
     * configuration's, the one next to the last flashed file, the setting's.
     * Never asks.
     */
    async findElf(): Promise<string | undefined> {
        const session = vscode.debug.activeDebugSession;
        const executable = session?.configuration?.executable;
        const candidates: string[] = [];
        if (typeof executable === 'string') {
            candidates.push(substitute(executable, session?.workspaceFolder));
        }
        candidates.push(...launchExecutables());
        const last = this.last();
        if (last) {
            candidates.push(last);
        }
        try {
            const configured = await this.configured();
            if (configured) {
                candidates.push(configured);
            }
        } catch {
            // Not built yet
        }
        for (const c of candidates) {
            const elf = elfOf(c);
            if (elf && fs.existsSync(elf) && ELF_EXTENSIONS.includes(path.extname(elf).toLowerCase())) {
                return elf;
            }
        }
        const found = await vscode.workspace.findFiles('**/*.{elf,axf}', EXCLUDE, 100);
        return newest(found.map(f => f.fsPath));
    }
}

function newest(files: string[]): string | undefined {
    let best: string | undefined;
    let time = -1;
    for (const f of files) {
        try {
            const m = fs.statSync(f).mtimeMs;
            if (m > time) {
                time = m;
                best = f;
            }
        } catch {
            // Gone meanwhile
        }
    }
    return best;
}
