/**
 * SVD files (peripheral registers) for a debug configuration: the one a
 * Keil project names, and those of the installed CMSIS packs.
 *
 * A .uvprojx names it as <SFDFile>$$Device:STM32F072CBTx$CMSIS\SVD\STM32F0x2.svd</SFDFile>,
 * relative to the folder of the pack in <PackID>Keil.STM32F0xx_DFP.2.1.0</PackID>:
 * <packs>/Keil/STM32F0xx_DFP/2.1.0/CMSIS/SVD/STM32F0x2.svd
 */
import * as fs from 'fs';
import * as path from 'path';

export interface KeilSvd {
    device?: string;
    vendor: string;
    pack: string;
    version: string;
    /** Inside the pack, with forward slashes */
    file: string;
}

function tag(text: string, name: string): string | undefined {
    const m = new RegExp(`<${name}>([^<]*)</${name}>`).exec(text);
    return m ? m[1].trim() : undefined;
}

/** What the first target of a .uvprojx says about its SVD file, if anything */
export function parseKeilSvd(uvprojx: string): KeilSvd | undefined {
    const sfd = tag(uvprojx, 'SFDFile');
    const packId = tag(uvprojx, 'PackID');
    if (!sfd || !packId) {
        return undefined;
    }
    // "$$Device:NAME$path" (path in the device's pack), or a path of its own
    const m = /^\$\$Device:([^$]*)\$(.+)$/.exec(sfd);
    const parts = /^([^.]+)\.(.+)\.(\d+\.\d+\.\d+[^.]*)$/.exec(packId);
    if (!m || !parts || !/\.svd$/i.test(m[2])) {
        return undefined;
    }
    return { device: m[1] || tag(uvprojx, 'Device'), vendor: parts[1], pack: parts[2], version: parts[3], file: m[2].replace(/\\/g, '/') };
}

/** Where CMSIS packs are installed on this computer (those that exist) */
export function packRoots(env: NodeJS.ProcessEnv = process.env, home = env.USERPROFILE ?? env.HOME ?? ''): string[] {
    const candidates = [
        env.CMSIS_PACK_ROOT,
        env.LOCALAPPDATA && path.join(env.LOCALAPPDATA, 'Arm', 'Packs'),    // Keil MDK 5.37+ and CMSIS-Toolbox (Windows)
        'C:\\Keil_v5\\ARM\\PACK',                                             // Older Keil MDK
        home && path.join(home, '.cache', 'arm', 'packs'),                  // CMSIS-Toolbox (Linux, macOS)
        home && path.join(home, 'Library', 'Application Support', 'Arm', 'Packs'),
    ];
    const out: string[] = [];
    for (const c of candidates) {
        if (c && !out.includes(c) && fs.existsSync(c)) {
            out.push(c);
        }
    }
    return out;
}

function versionKey(v: string): number[] {
    return v.split(/[.-]/).map(x => parseInt(x, 10) || 0);
}

/** The file of a Keil project's SVD in the installed packs: that version, else the newest installed */
export function findKeilSvd(svd: KeilSvd, roots: string[]): string | undefined {
    for (const root of roots) {
        const packDir = path.join(root, svd.vendor, svd.pack);
        let versions: string[];
        try {
            versions = fs.readdirSync(packDir);
        } catch {
            continue;
        }
        versions.sort((a, b) => {
            const x = versionKey(a);
            const y = versionKey(b);
            for (let i = 0; i < Math.max(x.length, y.length); i++) {
                if ((x[i] ?? 0) !== (y[i] ?? 0)) {
                    return (y[i] ?? 0) - (x[i] ?? 0);
                }
            }
            return 0;
        });
        for (const version of [svd.version, ...versions.filter(v => v !== svd.version)]) {
            const file = path.join(packDir, version, ...svd.file.split('/'));
            if (fs.existsSync(file)) {
                return file;
            }
        }
    }
    return undefined;
}

export interface PackSvd {
    file: string;
    /** vendor/pack/version */
    pack: string;
}

/** The .svd files of the installed packs (<root>/<vendor>/<pack>/<version>/…), at most limit */
export function listPackSvds(roots: string[], limit = 3000): PackSvd[] {
    const out: PackSvd[] = [];
    const walk = (dir: string, pack: string, depth: number) => {
        if (out.length >= limit || depth > 6) {
            return;
        }
        let entries: fs.Dirent[];
        try {
            entries = fs.readdirSync(dir, { withFileTypes: true });
        } catch {
            return;
        }
        for (const e of entries) {
            const full = path.join(dir, e.name);
            if (e.isDirectory()) {
                walk(full, pack, depth + 1);
            } else if (/\.svd$/i.test(e.name) && out.length < limit) {
                out.push({ file: full, pack });
            }
        }
    };
    for (const root of roots) {
        for (const vendor of safeDirs(root)) {
            for (const pack of safeDirs(path.join(root, vendor))) {
                for (const version of safeDirs(path.join(root, vendor, pack))) {
                    walk(path.join(root, vendor, pack, version), `${vendor}/${pack}/${version}`, 0);
                }
            }
        }
    }
    return out;
}

function safeDirs(dir: string): string[] {
    try {
        return fs.readdirSync(dir, { withFileTypes: true }).filter(e => e.isDirectory() && !e.name.startsWith('.')).map(e => e.name);
    } catch {
        return [];
    }
}
