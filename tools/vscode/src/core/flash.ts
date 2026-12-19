/**
 * Programming through the GDB port, as "load" does: the debugger skips the
 * sectors that already hold the data (incremental load), then qCRC checks
 * every segment. The checks before it follow gdbs.py cmd_flash().
 */
import { FlashRegion, RspClient, RspReadError, RspUnsupported, escapeBinary as escapeForWrite, gdbCrc32 } from './rsp';
import { Segment, imageSize } from './image';

export type FlashErrorCode =
    | 'no-driver'          // No flash driver (an FLM is needed)
    | 'outside-flash'      // A segment is not in the flash
    | 'keep'               // Would erase a protected range
    | 'keep-unchecked'     // Protected ranges set, but the GDB server tells no sectors to check them against
    | 'no-target'          // Neither the flash nor the CPUID can be read
    | 'read-protected'     // The flash cannot be read, the CPUID can: RDP
    | 'erase'
    | 'write'
    | 'done'
    | 'verify'
    | 'cancelled';

export class FlashError extends Error {
    constructor(readonly code: FlashErrorCode, message: string, readonly addr?: number) {
        super(message);
        this.name = 'FlashError';
    }
}

export const hex8 = (n: number) => '0x' + (n >>> 0).toString(16).toUpperCase().padStart(8, '0');

/**
 * "0x08000000-0x08004000" (end exclusive). Addresses are hex with or without
 * 0x: "08004000" is not decimal (that would protect nothing)
 */
export function parseRanges(items: readonly string[]): Array<[number, number]> {
    const out: Array<[number, number]> = [];
    for (const item of items) {
        const m = /^\s*((?:0[xX])?[0-9a-fA-F]+)\s*-\s*((?:0[xX])?[0-9a-fA-F]+)\s*$/.exec(item);
        if (!m) {
            throw new Error(`bad range "${item}"`);
        }
        const lo = parseHex(m[1]);
        const hi = parseHex(m[2]);
        if (hi <= lo) {
            throw new Error(`bad range "${item}": the end is not after the start`);
        }
        out.push([lo, hi]);
    }
    return out;
}

/**
 * Numbers of a setting that look meant as decimal, though read as hex (no
 * 0x, digits only, no leading zero, 6 digits at most: "65536",
 * "4096"), with what they were meant as in hex: [text, 0x…]
 */
export function decimalLooking(text: string): Array<[string, string]> {
    const out: Array<[string, string]> = [];
    for (const token of text.split(/[\s,\-]+/)) {
        if (/^[1-9][0-9]{1,5}$/.test(token)) {
            out.push([token, '0x' + parseInt(token, 10).toString(16).toUpperCase()]);
        }
    }
    return out;
}

/**
 * An address or size from a setting: hex with or without 0x ("08004000" is
 * not decimal, which would point somewhere else without a word)
 */
export function parseHex(text: string): number {
    const t = text.trim();
    if (!/^(0[xX])?[0-9a-fA-F]+$/.test(t)) {
        throw new Error(`not a hex number: "${text}"`);
    }
    return parseInt(t.replace(/^0[xX]/, ''), 16);
}

/** Hex with 0x, else hex if it has hex letters, else decimal */
export function parseNumber(text: string): number {
    const t = text.trim();
    if (/^0[xX][0-9a-fA-F]+$/.test(t)) {
        return parseInt(t.slice(2), 16);
    }
    if (/^[0-9]+$/.test(t)) {
        return parseInt(t, 10);
    }
    if (/^[0-9a-fA-F]+$/.test(t)) {
        return parseInt(t, 16);
    }
    throw new Error(`not a number: "${text}"`);
}

/**
 * The sectors to erase, merged. Segments may span several regions (the
 * debugger reports one per sector size: STM32F4 has 16K, 64K, 128K ones).
 */
export function eraseRanges(segments: Segment[], regions: FlashRegion[]): Array<[number, number]> {
    if (regions.length === 0) {
        throw new FlashError('no-driver', 'the target has no flash driver');
    }
    const sorted = [...regions].sort((a, b) => a.start - b.start);
    const erase: Array<[number, number]> = [];
    for (const segment of segments) {
        const end = segment.addr + segment.data.length;
        let covered = segment.addr;
        for (const r of sorted) {
            const lo = Math.max(covered, r.start);
            const hi = Math.min(end, r.start + r.length);
            if (lo >= hi) {
                continue;
            }
            if (lo !== covered) {
                break;  // A gap that is not flash
            }
            erase.push([r.start + Math.floor((lo - r.start) / r.blockSize) * r.blockSize,
                r.start + Math.ceil((hi - r.start) / r.blockSize) * r.blockSize]);
            covered = hi;
        }
        if (covered !== end) {
            throw new FlashError('outside-flash', `segment ${hex8(segment.addr)}-${hex8(end)} is outside the flash (` +
                sorted.map(r => `${hex8(r.start)}+0x${r.length.toString(16).toUpperCase()}`).join(', ') + ')', segment.addr);
        }
    }
    erase.sort((a, b) => a[0] - b[0]);
    const merged: Array<[number, number]> = [];
    for (const [lo, hi] of erase) {
        const last = merged[merged.length - 1];
        if (last && lo <= last[1]) {
            last[1] = Math.max(last[1], hi);
        } else {
            merged.push([lo, hi]);
        }
    }
    return merged;
}

/** [touched, protected] pairs: a protected range shares a sector to erase or a byte to write */
export function keepViolations(segments: Segment[], regions: FlashRegion[], keep: Array<[number, number]>):
    Array<{ lo: number; hi: number; keepLo: number; keepHi: number }> {
    const touched: Array<[number, number]> = segments.map(s => [s.addr, s.addr + s.data.length]);
    if (regions.length) {
        touched.push(...eraseRanges(segments, regions));
    }
    const bad: Array<{ lo: number; hi: number; keepLo: number; keepHi: number }> = [];
    const seen = new Set<string>();
    for (const [lo, hi] of touched) {
        for (const [keepLo, keepHi] of keep) {
            if (lo < keepHi && keepLo < hi) {
                const item = { lo: Math.max(lo, keepLo), hi: Math.min(hi, keepHi), keepLo, keepHi };
                const k = `${item.lo}-${item.hi}`;
                if (!seen.has(k)) {
                    seen.add(k);
                    bad.push(item);
                }
            }
        }
    }
    return bad;
}

export interface FlashProgress {
    phase: 'check' | 'erase' | 'write' | 'program' | 'verify' | 'reset';  // program: all at once, no byte count (J-Link Commander)
    done: number;   // Bytes written so far (write phase)
    total: number;
}

/** The GDB server's monitor commands to reset (halted / running) */
export interface ResetCommands {
    resetHalt: string[];
    resetRun: string[];
}

/** The debugger's and OpenOCD's */
export const DEFAULT_RESET: ResetCommands = { resetHalt: ['reset halt'], resetRun: ['reset run'] };

export interface FlashOptions {
    keep?: Array<[number, number]>;
    reset?: boolean;
    /** Monitor commands to reset with: DEFAULT_RESET when not given */
    monitor?: ResetCommands;
    onProgress?: (progress: FlashProgress) => void;
    isCancelled?: () => boolean;
}

export interface FlashResult {
    bytes: number;
    ms: number;
    reset: boolean;
}

/**
 * Throws FlashError no-target / read-protected when the image's first address
 * cannot be read: read protection when the CPUID still can be
 */
export async function checkReadable(rsp: RspClient, segments: Segment[]): Promise<void> {
    // Read protection: the flash cannot be read but the CPUID can
    try {
        // >>> 0: & gives a signed result, 0x90000000 (QSPI) would go out as "m-70000000"
        await rsp.read((segments[0].addr & ~3) >>> 0, 4);
    } catch (error) {
        // Only an error answer says the address cannot be read (a timeout says nothing)
        if (!(error instanceof RspReadError)) {
            throw error;
        }
        try {
            await rsp.read(0xe000ed00, 4);
        } catch (cpuid) {
            if (!(cpuid instanceof RspReadError)) {
                throw cpuid;
            }
            throw new FlashError('no-target', 'the target does not answer (CPUID cannot be read either)');
        }
        throw new FlashError('read-protected', `the flash at ${hex8(segments[0].addr)} cannot be read but the CPUID can: read protection (RDP)?`, segments[0].addr);
    }
}

/** Checks, then programs over an open (controlling) connection */
export async function programFlash(rsp: RspClient, segments: Segment[], options: FlashOptions = {}): Promise<FlashResult> {
    const total = imageSize(segments);
    const progress = (phase: FlashProgress['phase'], done = 0) => options.onProgress?.({ phase, done, total });
    const checkCancel = () => {
        if (options.isCancelled?.()) {
            throw new FlashError('cancelled', 'cancelled');
        }
    };
    const start = Date.now();
    progress('check');
    const regions = await rsp.flashRegions();
    const ranges = eraseRanges(segments, regions);
    if (options.keep?.length) {
        const bad = keepViolations(segments, regions, options.keep);
        if (bad.length) {
            throw new FlashError('keep', bad.map(b => `${hex8(b.lo)}-${hex8(b.hi)} in ${hex8(b.keepLo)}-${hex8(b.keepHi)}`).join('; '), bad[0].lo);
        }
    }
    await checkReadable(rsp, segments);
    checkCancel();
    const monitor = options.monitor ?? DEFAULT_RESET;
    for (const command of monitor.resetHalt) {
        await rsp.monitor(command);
    }
    progress('erase');
    for (const [lo, hi] of ranges) {
        checkCancel();
        const answer = (await rsp.command(`vFlashErase:${lo.toString(16)},${(hi - lo).toString(16)}`, 120000)).toString();
        if (answer !== 'OK') {
            throw new FlashError('erase', `erase ${hex8(lo)}-${hex8(hi)} failed (${answer})`, lo);
        }
    }
    // Worst case every byte is escaped
    const chunk = Math.max(256, Math.floor((rsp.packetSize - 64) / 2));
    let done = 0;
    progress('write', 0);
    for (const segment of segments) {
        for (let o = 0; o < segment.data.length; o += chunk) {
            checkCancel();
            const addr = segment.addr + o;
            const part = segment.data.subarray(o, o + chunk);
            const packet = Buffer.concat([Buffer.from(`vFlashWrite:${addr.toString(16)}:`, 'latin1'),
                escapeForWrite(part)]);
            const answer = (await rsp.command(packet, 120000)).toString();
            if (answer !== 'OK') {
                throw new FlashError('write', `write ${hex8(addr)} failed (${answer})`, addr);
            }
            done += part.length;
            progress('write', done);
        }
    }
    const finish = (await rsp.command('vFlashDone', 120000)).toString();
    if (finish !== 'OK') {
        throw new FlashError('done', `programming failed (vFlashDone: ${finish})`);
    }
    progress('verify', total);
    let crcSupported = true;
    for (const segment of segments) {
        let same: boolean;
        if (crcSupported) {
            try {
                same = await rsp.crc(segment.addr, segment.data.length) === gdbCrc32(segment.data);
            } catch (error) {
                if (!(error instanceof RspUnsupported)) {
                    throw error;
                }
                // No qCRC (J-Link's GDB server): read it back
                crcSupported = false;
                same = (await rsp.read(segment.addr, segment.data.length)).equals(segment.data);
            }
        } else {
            same = (await rsp.read(segment.addr, segment.data.length)).equals(segment.data);
        }
        if (!same) {
            throw new FlashError('verify', `verify failed: ${segment.data.length} bytes at ${hex8(segment.addr)} differ from the image`, segment.addr);
        }
    }
    const reset = options.reset !== false;
    if (reset) {
        progress('reset', total);
        for (const command of monitor.resetRun) {
            await rsp.monitor(command);
        }
    }
    return { bytes: total, ms: Date.now() - start, reset };
}

/** "3 of 16 sectors unchanged" after the last load in the debugger's log, if it tells */
export function unchangedSectors(log: string): { unchanged: number; sectors: number } | undefined {
    const done = log.lastIndexOf('Flash done:');
    if (done < 0) {
        return undefined;
    }
    const m = /(\d+) of (\d+) sectors unchanged/.exec(log.slice(done).split('\n').slice(0, 3).join('\n'));
    return m ? { unchanged: Number(m[1]), sectors: Number(m[2]) } : undefined;
}
