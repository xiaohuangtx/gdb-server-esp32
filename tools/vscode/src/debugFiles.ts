/**
 * The files of a gdb-esp32 debug configuration, picked from the project
 * instead of typed into launch.json:
 *   executable  the ELF / AXF with the symbols
 *   loadFile    what programs the target, for "Flash" and for the load
 *               before debugging: none = the executable itself, or a hex
 *               (Keil's .axf does not always load right through GDB)
 */
import * as fs from 'fs';
import * as path from 'path';
import * as vscode from 'vscode';
import { editArrayElement, findTopLevelArray, setArrayElement } from './core/jsonc';
import { findKeilSvd, listPackSvds, packRoots, parseKeilSvd } from './core/svd';
import { launchConfigurations, substitute } from './firmware';
import { projectFolder, t } from './util';

const EXCLUDE = '**/{node_modules,.git,.vscode-test,CMakeFiles}/**';
const ELF_PATTERN = '**/*.{elf,axf,ELF,AXF}';

/**
 * Mark of a configuration from the Run and Debug list (dynamic): what is
 * still to be picked when it starts. "loadFile": the ELF is chosen, the file
 * to program not yet; "all": both.
 */
export const PICK_KEY = '__gdbEsp32Pick';

export interface DebugFiles {
    executable: string;
    /** Absent: the executable programs the target */
    loadFile?: string;
}

interface Found {
    file: string;
    mtime: number;
}

interface FileItem extends vscode.QuickPickItem {
    file?: string;
    useElf?: boolean;
    browse?: boolean;
    enter?: boolean;
}

/** Files of the project, newest first */
async function find(pattern: string, folder: vscode.WorkspaceFolder | undefined): Promise<Found[]> {
    const uris = await vscode.workspace.findFiles(folder ? new vscode.RelativePattern(folder, pattern) : pattern, EXCLUDE, 500);
    const out: Found[] = [];
    for (const uri of uris) {
        try {
            out.push({ file: uri.fsPath, mtime: fs.statSync(uri.fsPath).mtimeMs });
        } catch {
            // Gone meanwhile
        }
    }
    return out.sort((a, b) => b.mtime - a.mtime);
}

/**
 * ${workspaceFolder}/… for a file in the folder, ${env:LOCALAPPDATA}/… or
 * ${userHome}/… for one of this user's (installed packs): launch.json then
 * works on other computers too
 */
export function configPath(file: string, folder: vscode.WorkspaceFolder | undefined): string {
    const bases: Array<[string | undefined, string]> = [
        [folder?.uri.fsPath, '${workspaceFolder}'],
        [process.env.LOCALAPPDATA, '${env:LOCALAPPDATA}'],
        [process.env.USERPROFILE ?? process.env.HOME, '${userHome}'],
    ];
    for (const [base, variable] of bases) {
        if (base) {
            const relative = path.relative(base, file);
            if (relative && !relative.startsWith('..') && !path.isAbsolute(relative)) {
                return variable + '/' + relative.split(path.sep).join('/');
            }
        }
    }
    return file;
}

function samePath(a: string, b: string): boolean {
    const norm = (p: string) => path.normalize(p).replace(/\\/g, '/').toLowerCase();
    return norm(a) === norm(b);
}

/** The value of a configuration's attribute, trimmed; '' when absent */
function text(value: unknown): string {
    return typeof value === 'string' ? value.trim() : '';
}

/**
 * A file from the list (current choice first), from a file dialog, or typed.
 * Returns the path as launch.json keeps it; '' for the useElf item.
 */
async function pickFile(options: {
    title: string;
    placeHolder: string;
    found: Found[];
    folder: vscode.WorkspaceFolder | undefined;
    current?: string;
    /** Before the files found: "none", recommendations */
    top?: FileItem[];
    /** After them, under a separator of this label */
    extra?: { label: string; items: FileItem[] };
    filters: Record<string, string[]>;
    enterPrompt: string;
    enterValue: string;
}): Promise<string | undefined> {
    const { folder } = options;
    const base = folder?.uri.fsPath;
    const current = options.current ? substitute(options.current, folder) : undefined;
    const found = [...options.found];
    const top = (options.top ?? []).map(item => {
        const isCurrent = current !== undefined && item.file !== undefined && samePath(item.file, current);
        return isCurrent ? { ...item, label: item.label.replace(/^\$\([\w-]+\)/, '$(check)'), detail: `${item.detail ?? ''} · ${t('current choice')}` } : item;
    });
    const listed = (file: string) => top.some(i => i.file && samePath(i.file, file));
    const extra = (options.extra?.items ?? []).filter(i => !i.file || !listed(i.file));
    if (current && !listed(current) && !found.some(f => samePath(f.file, current)) && !extra.some(i => i.file && samePath(i.file, current))) {
        let mtime = -1;
        try {
            mtime = fs.statSync(current).mtimeMs;
        } catch {
            // Not there (not built yet)
        }
        found.unshift({ file: current, mtime });
    }
    if (current) {
        // The current choice first
        found.sort((a, b) => (samePath(a.file, current) ? -1 : samePath(b.file, current) ? 1 : 0));
    }
    const items: FileItem[] = [...top];
    for (const f of found.filter(x => !listed(x.file))) {
        const isCurrent = current !== undefined && samePath(f.file, current);
        const when = f.mtime >= 0 ? new Date(f.mtime).toLocaleString() : t('not found (not built yet?)');
        items.push({
            label: `${isCurrent ? '$(check)' : '$(file)'} ${path.basename(f.file)}`,
            description: base ? path.relative(base, path.dirname(f.file)) || '.' : path.dirname(f.file),
            detail: when + (isCurrent ? ' · ' + t('current choice') : ''),
            file: f.file,
        });
    }
    if (extra.length) {
        items.push({ label: options.extra!.label, kind: vscode.QuickPickItemKind.Separator });
        items.push(...extra.map(i => (current && i.file && samePath(i.file, current) ? { ...i, label: `$(check) ${i.label}`, detail: t('current choice') } : i)));
    }
    items.push({ label: '', kind: vscode.QuickPickItemKind.Separator });
    items.push({ label: '$(folder-opened) ' + t('Browse…'), browse: true, alwaysShow: true });
    items.push({ label: '$(edit) ' + t('Enter a path…'), enter: true, alwaysShow: true });
    const choice = await vscode.window.showQuickPick(items, {
        title: options.title,
        placeHolder: options.placeHolder,
        matchOnDescription: true,
        ignoreFocusOut: true,
    });
    if (!choice) {
        return undefined;
    }
    if (choice.useElf) {
        return '';
    }
    if (choice.browse) {
        const picked = await vscode.window.showOpenDialog({
            title: options.title,
            canSelectMany: false,
            filters: { ...options.filters, [t('All files')]: ['*'] },
            defaultUri: current && fs.existsSync(path.dirname(current)) ? vscode.Uri.file(path.dirname(current)) : folder?.uri,
        });
        return picked?.[0] ? configPath(picked[0].fsPath, folder) : undefined;
    }
    if (choice.enter) {
        const typed = await vscode.window.showInputBox({
            title: options.title,
            prompt: options.enterPrompt,
            value: options.current ?? options.enterValue,
            ignoreFocusOut: true,
            validateInput: value => (value.trim() ? undefined : t('Enter a path')),
        });
        return typed?.trim() || undefined;
    }
    return choice.file ? configPath(choice.file, folder) : undefined;
}

/** The ELF / AXF to debug */
export async function pickExecutable(folder: vscode.WorkspaceFolder | undefined, current?: string): Promise<string | undefined> {
    const found = await find(ELF_PATTERN, folder);
    return pickFile({
        title: t('Firmware to debug (ELF / AXF, with the symbols)'),
        placeHolder: found.length ? t('Found {0} in the project, newest first', found.length)
            : t('No .elf or .axf file in the project (not built yet?): browse for it or enter its path'),
        found,
        folder,
        current,
        filters: { [t('ELF / AXF')]: ['elf', 'axf', 'out'] },
        enterPrompt: t('Path of the ELF / AXF file; ${workspaceFolder} may be used. It need not exist yet.'),
        enterValue: '${workspaceFolder}/build/firmware.elf',
    });
}

/** What programs the target: '' = the executable itself, or a hex */
export async function pickLoadFile(folder: vscode.WorkspaceFolder | undefined, executable: string, current?: string): Promise<string | undefined> {
    const elf = substitute(executable, folder);
    const stem = elf.slice(0, elf.length - path.extname(elf).length);
    // The hex of the same build first, then those next to it, then the newest
    const rank = (f: string) => (samePath(f.slice(0, f.length - path.extname(f).length), stem) ? 0 : samePath(path.dirname(f), path.dirname(elf)) ? 1 : 2);
    const found = (await find('**/*.{hex,ihex,HEX}', folder)).sort((a, b) => rank(a.file) - rank(b.file));
    return pickFile({
        title: t('File to program (Flash, and the load before debugging)'),
        placeHolder: t('Default: {0} itself. For Keil, choose the .hex it writes (Options for Target > Output > Create HEX File).', path.basename(elf)),
        found,
        folder,
        current: current || undefined,
        top: [{
            label: `${current ? '$(file-binary)' : '$(check)'} ${t('The ELF / AXF itself (default)')}`,
            description: path.basename(elf),
            detail: t('GDB loads the debug file. Keil .axf files may not load right this way: choose the hex then.') + (current ? '' : ' · ' + t('current choice')),
            useElf: true,
        }],
        filters: { 'Intel HEX': ['hex', 'ihex'] },
        enterPrompt: t('Path of the hex file; ${workspaceFolder} may be used. It need not exist yet.'),
        enterValue: '${workspaceFolder}/build/firmware.hex',
    });
}

/**
 * The SVD file for the peripheral registers view: '' = none. Offered: the
 * one each Keil project (.uvprojx) names, the project's .svd files, those
 * of the installed CMSIS packs (Keil's, CMSIS-Toolbox's).
 */
export async function pickSvdFile(folder: vscode.WorkspaceFolder | undefined, current?: string): Promise<string | undefined> {
    const roots = packRoots();
    const base = folder?.uri.fsPath;
    const recommended: FileItem[] = [];
    const projects = await vscode.workspace.findFiles(folder ? new vscode.RelativePattern(folder, '**/*.uvprojx') : '**/*.uvprojx', EXCLUDE, 10);
    for (const uri of projects) {
        try {
            const svd = parseKeilSvd(fs.readFileSync(uri.fsPath, 'utf8'));
            const file = svd && findKeilSvd(svd, roots, path.dirname(uri.fsPath));
            if (file && !recommended.some(r => r.file && samePath(r.file, file))) {
                recommended.push({
                    label: `$(star-full) ${path.basename(file)}`,
                    description: svd!.device,
                    detail: t('Named by the Keil project {0}', base ? path.relative(base, uri.fsPath) : path.basename(uri.fsPath)),
                    file,
                });
            }
        } catch {
            // Not readable: not offered
        }
    }
    const found = await find('**/*.{svd,SVD}', folder);
    const packs = listPackSvds(roots).sort((a, b) => path.basename(a.file).localeCompare(path.basename(b.file)));
    return pickFile({
        title: t('SVD file (peripheral registers view)'),
        placeHolder: recommended.length ? t('The one named by the Keil project comes first; type to search the chip, e.g. F103')
            : t('Type to search the chip, e.g. F103'),
        found,
        folder,
        current: current || undefined,
        top: [{
            label: `${current ? '$(circle-slash)' : '$(check)'} ${t('No SVD file')}`,
            detail: t('The peripheral registers view stays empty') + (current ? '' : ' · ' + t('current choice')),
            useElf: true,
        }, ...recommended],
        extra: {
            label: t('Installed CMSIS packs'),
            items: packs.map(p => ({ label: `$(file) ${path.basename(p.file)}`, description: p.pack, file: p.file })),
        },
        filters: { SVD: ['svd'] },
        enterPrompt: t('Path of the SVD file; ${workspaceFolder} and ${env:NAME} may be used.'),
        enterValue: '${workspaceFolder}/chip.svd',
    });
}

/** Both, one after the other; undefined when cancelled */
export async function pickDebugFiles(folder: vscode.WorkspaceFolder | undefined, current?: Record<string, unknown>): Promise<DebugFiles | undefined> {
    const executable = await pickExecutable(folder, text(current?.executable) || undefined);
    if (executable === undefined) {
        return undefined;
    }
    const loadFile = await pickLoadFile(folder, executable, text(current?.loadFile) || undefined);
    if (loadFile === undefined) {
        return undefined;
    }
    return loadFile ? { executable, loadFile } : { executable };
}

/** A launch configuration with these files */
export function withFiles(cfg: vscode.DebugConfiguration, files: DebugFiles): vscode.DebugConfiguration {
    const out: vscode.DebugConfiguration = { ...cfg, executable: files.executable };
    if (files.loadFile) {
        out.loadFile = files.loadFile;
    } else {
        delete out.loadFile;
    }
    return out;
}

export function newConfiguration(files: DebugFiles, name = 'GDB-ESP32'): vscode.DebugConfiguration {
    return withFiles({ type: 'gdb-esp32', request: 'launch', name, executable: '', runToEntryPoint: 'main' }, files);
}

/**
 * For "GDB-ESP32…" in the Run and Debug list: one entry per ELF / AXF of the
 * project (newest first), then one to browse or type it. Starting one asks
 * for the file to program, then keeps the configuration in launch.json.
 */
export async function dynamicConfigurations(folder: vscode.WorkspaceFolder | undefined): Promise<vscode.DebugConfiguration[]> {
    const base = folder?.uri.fsPath;
    const found = (await find(ELF_PATTERN, folder)).slice(0, 20);
    const out: vscode.DebugConfiguration[] = found.map(f => ({
        type: 'gdb-esp32', request: 'launch',
        name: t('Debug {0}', base ? path.relative(base, f.file).split(path.sep).join('/') : path.basename(f.file)),
        executable: configPath(f.file, folder), runToEntryPoint: 'main', [PICK_KEY]: 'loadFile',
    }));
    out.push({ type: 'gdb-esp32', request: 'launch', name: t('Choose the debug files (ELF / AXF, hex)…'), executable: '', [PICK_KEY]: 'all' });
    return out;
}

/** A gdb-esp32 configuration of launch.json for this executable, if there is one */
export function savedFor(folder: vscode.WorkspaceFolder, executable: string): vscode.DebugConfiguration | undefined {
    const file = substitute(executable, folder);
    const matches = folderConfigurations(folder).filter(c => c?.type === 'gdb-esp32' && typeof c.name === 'string'
        && text(c.executable) && samePath(substitute(text(c.executable), folder), file));
    // One saved by us or by hand first, not a dynamic one written as it was (gear button)
    return matches.find(c => !c[PICK_KEY]) ?? matches[0];
}

/** A name for a new configuration: "GDB-ESP32", or with the file's name when taken by another file */
export function newName(folder: vscode.WorkspaceFolder | undefined, executable: string): string {
    const taken = (name: string) => folder !== undefined && folderConfigurations(folder).some(c => c?.name === name
        && !(c?.type === 'gdb-esp32' && samePath(substitute(text(c.executable), folder), substitute(executable, folder))));
    const name = 'GDB-ESP32';
    return taken(name) ? `${name} (${path.basename(substitute(executable, folder))})` : name;
}

/** The configurations in this folder's .vscode/launch.json */
function folderConfigurations(folder: vscode.WorkspaceFolder): any[] {
    const info = vscode.workspace.getConfiguration('launch', folder.uri).inspect<any[]>('configurations');
    const value = info?.workspaceFolderValue ?? (vscode.workspace.workspaceFile ? undefined : info?.workspaceValue);
    return Array.isArray(value) ? [...value] : [];
}

/**
 * Writes a gdb-esp32 configuration to the folder's launch.json: replaces the
 * one of the same name, else adds it
 */
export async function saveConfiguration(folder: vscode.WorkspaceFolder, cfg: vscode.DebugConfiguration): Promise<void> {
    const launch = vscode.workspace.getConfiguration('launch', folder.uri);
    const list = folderConfigurations(folder);
    const index = list.findIndex(c => c?.type === 'gdb-esp32' && c?.name === cfg.name);
    // Only what the user would write (no variables resolved, nothing of ours)
    const clean: Record<string, unknown> = {};
    for (const [key, value] of Object.entries(cfg)) {
        if (value !== undefined && !key.startsWith('__')) {
            clean[key] = value;
        }
    }
    if (await editLaunchJson(folder, list.length, index >= 0 ? index : list.length, index >= 0 ? list[index] : undefined, clean)) {
        return;
    }
    if (index >= 0) {
        list[index] = clean;
    } else {
        list.push(clean);
    }
    if (!folderConfigurations(folder).length) {
        await launch.update('version', '0.2.0', vscode.ConfigurationTarget.WorkspaceFolder);
    }
    // Rewrites the whole array (comments in it go): only where launch.json could not be edited in place
    await launch.update('configurations', list, vscode.ConfigurationTarget.WorkspaceFolder);
}

/**
 * Changes one configuration in .vscode/launch.json in place (the others,
 * the comments and the layout stay, inside it too); false when the file is not there or
 * does not hold the configurations VS Code read (then the settings API writes)
 */
async function editLaunchJson(folder: vscode.WorkspaceFolder, count: number, index: number, oldValue: unknown, value: unknown): Promise<boolean> {
    const uri = vscode.Uri.joinPath(folder.uri, '.vscode', 'launch.json');
    if (!fs.existsSync(uri.fsPath)) {
        return false;
    }
    try {
        const document = await vscode.workspace.openTextDocument(uri);
        const text = document.getText();
        const span = findTopLevelArray(text, 'configurations');
        if (!span || span.elements.length !== count) {
            return false;
        }
        // An existing one: only the properties that changed (comments inside it stay)
        const change = index < span.elements.length ? editArrayElement(text, span, index, oldValue, value) : setArrayElement(text, span, index, value);
        const wasDirty = document.isDirty;
        const edit = new vscode.WorkspaceEdit();
        edit.replace(uri, new vscode.Range(document.positionAt(change.start), document.positionAt(change.end)), change.text);
        if (!await vscode.workspace.applyEdit(edit)) {
            return false;
        }
        // Saved as the settings API would; with unsaved changes of the user's, left for the user to save
        if (!wasDirty) {
            await document.save();
        }
        return true;
    } catch {
        return false;
    }
}

/**
 * The gdb-esp32 configuration the actions view describes: the current
 * project's first (multi-root), one with its files chosen before an entry
 * of the Run and Debug list saved as it was (gear button, files still to pick)
 */
function describedConfiguration(): any | undefined {
    const project = projectFolder();
    const ours = launchConfigurations().filter(c => c.config.type === 'gdb-esp32')
        .sort((a, b) => Number(b.folder === project) - Number(a.folder === project))
        .map(c => c.config);
    return ours.find(c => !c[PICK_KEY] && text(c.executable)) ?? ours.find(c => text(c.executable) && c[PICK_KEY] !== 'all');
}

/** For the actions view: "app.axf → app.hex" */
export function describeDebugFiles(): string {
    const found = describedConfiguration();
    const executable = text(found?.executable);
    if (!executable) {
        return t('not chosen yet');
    }
    // A Run and Debug entry: the file to program is asked for when it starts
    const loadFile = found[PICK_KEY] ? '' : text(found.loadFile);
    return path.basename(executable) + (loadFile ? ` → ${path.basename(loadFile)}` : '');
}

/** For the actions view: the SVD file */
export function describeSvd(): string {
    const svd = text(describedConfiguration()?.svdFile);
    return svd ? path.basename(svd) : t('not chosen yet');
}

/**
 * The project and the gdb-esp32 configuration of its launch.json to change
 * (asked when there are several); cfg undefined when there is none yet
 */
async function chooseConfiguration(): Promise<{ folder: vscode.WorkspaceFolder; cfg?: vscode.DebugConfiguration } | undefined> {
    const folders = vscode.workspace.workspaceFolders ?? [];
    const folder = folders.length > 1 ? await vscode.window.showWorkspaceFolderPick({ placeHolder: t('Project of the debug configuration') }) : folders[0];
    if (!folder) {
        if (!folders.length) {
            void vscode.window.showErrorMessage(t('Open the project folder first: the choice is kept in its .vscode/launch.json.'));
        }
        return undefined;
    }
    const ours = folderConfigurations(folder).filter(c => c?.type === 'gdb-esp32' && typeof c.name === 'string' && !c[PICK_KEY]);
    if (ours.length <= 1) {
        return { folder, cfg: ours[0] };
    }
    const choice = await vscode.window.showQuickPick(ours.map(c => ({
        label: c.name as string,
        description: [text(c.executable), text(c.loadFile)].filter(Boolean).map(f => path.basename(f)).join(' → '),
        cfg: c as vscode.DebugConfiguration,
    })), { title: t('Debug configuration to change'), ignoreFocusOut: true });
    return choice ? { folder, cfg: choice.cfg } : undefined;
}

async function save(folder: vscode.WorkspaceFolder, cfg: vscode.DebugConfiguration, what: string): Promise<void> {
    try {
        await saveConfiguration(folder, cfg);
    } catch (error) {
        void vscode.window.showErrorMessage(t('Cannot write .vscode/launch.json: {0}', error instanceof Error ? error.message : String(error)));
        return;
    }
    void vscode.window.showInformationMessage(t('Debug configuration "{0}" in .vscode/launch.json: {1}', cfg.name, what));
}

/** The command: picks the SVD file of a gdb-esp32 configuration (its debug files first when there is none) */
export async function selectSvdFile(): Promise<void> {
    const chosen = await chooseConfiguration();
    if (!chosen) {
        return;
    }
    let cfg = chosen.cfg;
    if (!cfg) {
        const files = await pickDebugFiles(chosen.folder);
        if (!files) {
            return;
        }
        cfg = newConfiguration(files);
    }
    const svd = await pickSvdFile(chosen.folder, text(cfg.svdFile) || undefined);
    if (svd === undefined) {
        return;
    }
    const updated: vscode.DebugConfiguration = { ...cfg };
    if (svd) {
        updated.svdFile = svd;
    } else {
        delete updated.svdFile;
    }
    await save(chosen.folder, updated, svd ? 'SVD ' + path.basename(svd) : t('No SVD file'));
}

/**
 * The command: picks the files of a gdb-esp32 configuration (which one, when
 * there are several) and writes them to launch.json; makes one when there is none
 */
export async function selectDebugFiles(): Promise<void> {
    const chosen = await chooseConfiguration();
    if (!chosen) {
        return;
    }
    const files = await pickDebugFiles(chosen.folder, chosen.cfg);
    if (!files) {
        return;
    }
    const updated = chosen.cfg ? withFiles(chosen.cfg, files) : newConfiguration(files);
    await save(chosen.folder, updated, path.basename(files.executable) + (files.loadFile ? ` → ${path.basename(files.loadFile)}` : ''));
}
