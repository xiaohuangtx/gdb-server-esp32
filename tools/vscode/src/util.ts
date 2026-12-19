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

export function config(scope?: vscode.ConfigurationScope): vscode.WorkspaceConfiguration {
    return vscode.workspace.getConfiguration('gdbEsp32', scope ?? vscode.workspace.workspaceFolders?.[0]);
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
