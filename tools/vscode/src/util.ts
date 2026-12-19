import * as fs from 'fs';
import * as path from 'path';
import * as vscode from 'vscode';
import { Lang } from './core/fault';

/**
 * The language of the extension's own texts: the gdbEsp32.language setting
 * (Chinese by default), not VS Code's display language, and switched at once
 * when the setting changes. vscode.l10n is not used: its bundle follows VS
 * Code's language and is only loaded when the extension starts. Texts in
 * package.json (command titles, setting descriptions) stay VS Code's to
 * translate (package.nls.*.json), in its display language.
 */
type UiLanguage = 'zh-cn' | 'en';

let uiLanguage: UiLanguage | undefined;
let bundle: Record<string, string> | undefined;

function readLanguage(): UiLanguage {
    const setting = vscode.workspace.getConfiguration('gdbEsp32').get<string>('language', 'zh-cn');
    if (setting === 'zh-cn' || setting === 'en') {
        return setting;
    }
    // "auto": as VS Code
    return vscode.env.language.toLowerCase().startsWith('zh') ? 'zh-cn' : 'en';
}

function language(): UiLanguage {
    return uiLanguage ??= readLanguage();
}

function translations(): Record<string, string> {
    if (!bundle) {
        try {
            // out/src/util.js -> l10n/
            bundle = JSON.parse(fs.readFileSync(path.join(__dirname, '..', '..', 'l10n', 'bundle.l10n.zh-cn.json'), 'utf8')) as Record<string, string>;
        } catch {
            bundle = {};
        }
    }
    return bundle;
}

/** A text in the extension's language; {0}, {1}… are the arguments */
export function t(message: string, ...args: Array<string | number | boolean>): string {
    const text = language() === 'zh-cn' ? translations()[message] ?? message : message;
    return args.length ? text.replace(/\{(\d+)\}/g, (all, n: string) => (Number(n) < args.length ? String(args[Number(n)]) : all)) : text;
}

/** Runs when gdbEsp32.language changes, after the texts switched */
export function onDidChangeLanguage(listener: () => void): vscode.Disposable {
    return vscode.workspace.onDidChangeConfiguration(e => {
        if (e.affectsConfiguration('gdbEsp32.language')) {
            uiLanguage = undefined;
            listener();
        }
    });
}

/** Language of texts made outside l10n (fault findings) */
export function lang(): Lang {
    return language() === 'zh-cn' ? 'zh' : 'en';
}

export function errorMessage(error: unknown): string {
    return error instanceof Error ? error.message : String(error);
}

export function formatBytes(n: number): string {
    if (n >= 1024 * 1024) {
        return `${(n / 1024 / 1024).toFixed(n % (1024 * 1024) ? 1 : 0)} MB`;
    }
    if (n >= 1024) {
        return `${(n / 1024).toFixed(n % 1024 ? 1 : 0)} KB`;
    }
    return `${n} B`;
}

/** The settings; without a scope, the current project's (multi-root: the active editor's folder) */
export function config(scope?: vscode.ConfigurationScope): vscode.WorkspaceConfiguration {
    return vscode.workspace.getConfiguration('gdbEsp32', scope ?? projectFolder());
}

/**
 * The project a command works on (multi-root): the file's folder, else the
 * active editor's, else the first one
 */
export function projectFolder(file?: string | vscode.Uri): vscode.WorkspaceFolder | undefined {
    if (file !== undefined) {
        const uri = typeof file === 'string' ? vscode.Uri.file(file) : file;
        return vscode.workspace.getWorkspaceFolder(uri) || projectFolder();
    }
    const editor = vscode.window.activeTextEditor?.document.uri;
    const folders = vscode.workspace.workspaceFolders ?? [];
    const found = editor && vscode.workspace.getWorkspaceFolder(editor);
    if (found) {
        lastProject = found;
        return found;
    }
    // No editor of the workspace active (a preview, an output, a file outside it): the project last worked on
    return lastProject && folders.includes(lastProject) ? lastProject : folders[0];
}

let lastProject: vscode.WorkspaceFolder | undefined;

/**
 * Saves a project setting (the chip, the target config) where it takes
 * effect for the folder: its folder's settings when set there (they hide
 * the workspace's), else the workspace's (the user's without a workspace)
 */
export async function saveProjectSetting(key: string, value: string, folder?: vscode.WorkspaceFolder): Promise<void> {
    const scope = folder ?? projectFolder();
    const cfg = config(scope);
    const target = cfg.inspect(key)?.workspaceFolderValue !== undefined ? vscode.ConfigurationTarget.WorkspaceFolder
        : vscode.workspace.workspaceFolders ? vscode.ConfigurationTarget.Workspace : vscode.ConfigurationTarget.Global;
    await cfg.update(key, value, target);
}

const hexWarned = new Set<string>();

/**
 * Once per value: numbers of a setting read as hex that look written as
 * decimal ("65536" is 0x65536). The setting is used as it is.
 */
export function warnDecimal(key: string, value: string, looking: Array<[string, string]>): void {
    if (!looking.length || hexWarned.has(key + '\0' + value)) {
        return;
    }
    hexWarned.add(key + '\0' + value);
    const [text, meant] = looking[0];
    void vscode.window.showWarningMessage(t('gdbEsp32.{0}: "{1}" is read as hex (0x{1}). If {1} was meant, write {2}.', key, text, meant));
}

/** An executable on the PATH, as the shell would find it */
export function which(name: string): string | undefined {
    const exts = process.platform === 'win32' ? (process.env.PATHEXT ?? '.EXE;.CMD;.BAT').split(';').map(e => e.toLowerCase()) : [''];
    for (const dir of (process.env.PATH ?? '').split(path.delimiter).filter(Boolean)) {
        for (const ext of exts) {
            const file = path.join(dir, name + ext);
            try {
                if (fs.statSync(file).isFile()) {
                    return file;
                }
            } catch {
                // Not there
            }
        }
    }
    return undefined;
}
