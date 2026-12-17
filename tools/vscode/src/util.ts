import * as vscode from 'vscode';
import { Lang } from './core/fault';

export const t = vscode.l10n.t;

/** Language of texts made outside l10n (fault findings) */
export function lang(): Lang {
    return vscode.env.language.toLowerCase().startsWith('zh') ? 'zh' : 'en';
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
