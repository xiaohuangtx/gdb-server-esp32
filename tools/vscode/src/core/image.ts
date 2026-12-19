/**
 * Firmware images to program: Intel HEX, ELF (GCC .elf, Keil .axf, IAR / TI
 * .out) and raw .bin, as tools/skill/scripts/gdbs.py load_image() does.
 */
import * as fs from 'fs';
import * as path from 'path';

export interface Segment {
    addr: number;
    data: Buffer;
}

export class ImageError extends Error {
    constructor(message: string) {
        super(message);
        this.name = 'ImageError';
    }
}

const PAGE = 4096;

/** Bytes painted at addresses; later writes win (as the admin page and objcopy do) */
class SparseMemory {
    private pages = new Map<number, { data: Uint8Array; used: Uint8Array }>();

    write(addr: number, data: Uint8Array): void {
        for (let i = 0; i < data.length;) {
            const a = addr + i;
            const index = Math.floor(a / PAGE);
            const offset = a - index * PAGE;
            const n = Math.min(PAGE - offset, data.length - i);
            let page = this.pages.get(index);
            if (!page) {
                page = { data: new Uint8Array(PAGE), used: new Uint8Array(PAGE) };
                this.pages.set(index, page);
            }
            page.data.set(data.subarray(i, i + n), offset);
            page.used.fill(1, offset, offset + n);
            i += n;
        }
    }

    /** Contiguous runs, by address */
    segments(): Segment[] {
        const out: Segment[] = [];
        let start = -1;
        let run: number[] = [];
        let next = -1;
        const flush = () => {
            if (start >= 0 && run.length) {
                out.push({ addr: start, data: Buffer.from(run) });
            }
            start = -1;
            run = [];
        };
        for (const index of [...this.pages.keys()].sort((a, b) => a - b)) {
            const page = this.pages.get(index)!;
            for (let i = 0; i < PAGE; i++) {
                const a = index * PAGE + i;
                if (!page.used[i]) {
                    if (start >= 0) {
                        flush();
                    }
                    continue;
                }
                if (start >= 0 && a !== next) {
                    flush();
                }
                if (start < 0) {
                    start = a;
                }
                run.push(page.data[i]);
                next = a + 1;
            }
        }
        flush();
        return out;
    }
}

export function parseIntelHex(text: string, name = 'hex'): Segment[] {
    const memory = new SparseMemory();
    let base = 0;
    let segmented = false;   // Base from a type 02 record (8086 segment): offsets wrap within its 64 KB
    const lines = text.split(/\r?\n/);
    for (let n = 0; n < lines.length; n++) {
        const line = lines[n].trim();
        if (!line) {
            continue;
        }
        if (!line.startsWith(':') || !/^:[0-9a-fA-F]+$/.test(line) || line.length % 2 === 0) {
            throw new ImageError(`${name}:${n + 1}: not an Intel HEX record`);
        }
        const b = Buffer.from(line.slice(1), 'hex');
        let sum = 0;
        for (const x of b) {
            sum = (sum + x) & 0xff;
        }
        if (b.length !== b[0] + 5 || sum !== 0) {
            throw new ImageError(`${name}:${n + 1}: bad length or checksum`);
        }
        const type = b[3];
        const data = b.subarray(4, 4 + b[0]);
        if (type === 0) {
            const offset = (b[1] << 8) | b[2];
            const fits = 0x10000 - offset;
            if (segmented && data.length > fits) {
                // Past the end of the segment: the rest at its start (the specification's 16-bit offset)
                memory.write(base + offset, data.subarray(0, fits));
                memory.write(base, data.subarray(fits));
            } else {
                memory.write(base + offset, data);
            }
        } else if (type === 1) {
            break;
        } else if ((type === 2 || type === 4) && data.length >= 2) {
            base = ((data[0] << 8) | data[1]) * (type === 2 ? 16 : 65536);
            segmented = type === 2;
        }
    }
    return memory.segments();
}

/** Intel HEX of the segments (data records of 16 bytes, type 04 for the upper address) */
export function toIntelHex(segments: Segment[]): string {
    const record = (type: number, addr: number, data: Uint8Array) => {
        const bytes = [data.length, (addr >> 8) & 0xff, addr & 0xff, type, ...data];
        const sum = (0x100 - (bytes.reduce((a, b) => a + b, 0) & 0xff)) & 0xff;
        return ':' + [...bytes, sum].map(b => b.toString(16).toUpperCase().padStart(2, '0')).join('');
    };
    const lines: string[] = [];
    let upper = -1;
    for (const segment of segments) {
        for (let o = 0; o < segment.data.length;) {
            const addr = segment.addr + o;
            const high = Math.floor(addr / 0x10000);
            if (high !== upper) {
                lines.push(record(4, 0, Uint8Array.of((high >> 8) & 0xff, high & 0xff)));
                upper = high;
            }
            // Not across a 64 KB boundary: the offset is 16 bits
            const n = Math.min(16, segment.data.length - o, 0x10000 - (addr & 0xffff));
            lines.push(record(0, addr & 0xffff, segment.data.subarray(o, o + n)));
            o += n;
        }
    }
    lines.push(':00000001FF');
    return lines.join('\n') + '\n';
}

export function isElf(data: Buffer): boolean {
    return data.length >= 4 && data[0] === 0x7f && data[1] === 0x45 && data[2] === 0x4c && data[3] === 0x46;
}

const MACHINES: Record<number, string> = { 3: 'x86', 62: 'x86-64', 94: 'Xtensa (ESP32)', 183: 'AArch64', 243: 'RISC-V' };

interface ElfSection { name: string; type: number; flags: number; addr: number; offset: number; size: number }
interface ElfProgram { type: number; offset: number; vaddr: number; paddr: number; filesz: number; memsz: number }

/** The program and section headers of a 32-bit little-endian ELF (throws on a damaged one) */
function readTables(d: Buffer): { programs: ElfProgram[]; sections: ElfSection[] } {
    const phoff = d.readUInt32LE(28);
    const shoff = d.readUInt32LE(32);
    const phentsize = d.readUInt16LE(42);
    const phnum = d.readUInt16LE(44);
    const shentsize = d.readUInt16LE(46);
    const shnum = d.readUInt16LE(48);
    const shstrndx = d.readUInt16LE(50);
    const programs: ElfProgram[] = [];
    for (let i = 0; i < phnum; i++) {
        const o = phoff + i * phentsize;
        programs.push({
            type: d.readUInt32LE(o), offset: d.readUInt32LE(o + 4), vaddr: d.readUInt32LE(o + 8),
            paddr: d.readUInt32LE(o + 12), filesz: d.readUInt32LE(o + 16), memsz: d.readUInt32LE(o + 20),
        });
    }
    const raw: Array<[number, ElfSection]> = [];
    for (let i = 0; i < shnum && shoff; i++) {
        const o = shoff + i * shentsize;
        raw.push([d.readUInt32LE(o), {
            name: '', type: d.readUInt32LE(o + 4), flags: d.readUInt32LE(o + 8), addr: d.readUInt32LE(o + 12),
            offset: d.readUInt32LE(o + 16), size: d.readUInt32LE(o + 20),
        }]);
    }
    const strtab = shstrndx < raw.length ? raw[shstrndx][1].offset : 0;
    const sections = raw.map(([nameOffset, section]) => {
        if (strtab) {
            const start = strtab + nameOffset;
            const end = d.indexOf(0, start);
            section.name = d.toString('latin1', start, end < 0 ? d.length : end);
        }
        return section;
    });
    return { programs, sections };
}

/**
 * What goes into the flash, as each toolchain's own hex:
 * - Keil (armlink): whole load regions from the program headers, padding
 *   between sections included (objcopy would put the RW data at its RAM address)
 * - GCC and the others: the SHF_ALLOC sections with contents, at the load
 *   address of the segment they are in; gaps between them are left alone
 *   (a parameter area may be there)
 */
export function elfLoadSegments(d: Buffer, name = 'elf'): Segment[] {
    if (!isElf(d)) {
        throw new ImageError(`${name} is not an ELF file`);
    }
    if (d.length < 52) {
        throw new ImageError(`${name} is incomplete`);
    }
    if (d[5] !== 1) {
        throw new ImageError(`${name} is a big-endian ELF, not supported`);
    }
    const is64 = d[4] === 2;
    const machine = d.readUInt16LE(18);
    const type = d.readUInt16LE(16);
    if (is64 || machine !== 40) {
        throw new ImageError(`${name} is an ELF for ${MACHINES[machine] ?? 'machine ' + machine}${is64 ? ' (64-bit)' : ''}, not ARM Cortex-M firmware`);
    }
    if (type !== 2) {
        throw new ImageError(`${name} is not a linked executable (ELF type ${type}${type === 1 ? ', an object file' : ''})`);
    }
    try {
        const { programs, sections } = readTables(d);
        const loads = programs.filter(p => p.type === 1 && p.filesz > 0);
        for (const p of loads) {
            if (p.offset + p.filesz > d.length) {
                throw new ImageError(`${name} is incomplete: a load segment runs past the end of the file (build interrupted?)`);
            }
        }
        const comment = sections.find(s => s.name === '.comment');
        const commentText = comment ? d.toString('latin1', comment.offset, comment.offset + comment.size) : '';
        const armlink = commentText.includes('Tool: armlink') || commentText.includes('ArmLink');
        // SHF_ALLOC, not NOBITS, not empty
        const contents = sections.filter(s => (s.flags & 2) && s.type !== 8 && s.size);
        const out: Segment[] = [];
        if (armlink || contents.length === 0) {
            for (const p of loads) {
                out.push({ addr: p.paddr, data: Buffer.from(d.subarray(p.offset, p.offset + p.filesz)) });
            }
        } else {
            for (const s of contents) {
                const p = loads.find(x => x.offset <= s.offset && s.offset + s.size <= x.offset + x.filesz);
                if (p) {
                    out.push({ addr: p.paddr + (s.offset - p.offset), data: Buffer.from(d.subarray(s.offset, s.offset + s.size)) });
                }
            }
        }
        if (out.length === 0) {
            throw new ImageError(`${name} has no data to program`);
        }
        const memory = new SparseMemory();
        for (const s of out) {
            memory.write(s.addr, s.data);
        }
        return memory.segments();
    } catch (error) {
        if (error instanceof ImageError) {
            throw error;
        }
        throw new ImageError(`${name} is damaged or incomplete (${(error as Error).message})`);
    }
}

export const ELF_EXTENSIONS = ['.elf', '.axf', '.out'];

/**
 * Whether GDB's "load" of this ELF would program something else than its
 * load image: a section with contents whose address is in no load segment
 * (GDB warns "Loadable section ... outside of ELF segments" and loads it at
 * that address). Keil's armlink does this: its RW data section has the RAM
 * address only, so GDB writes the initial values to RAM, not to the flash
 * where the startup code copies them from.
 */
export function gdbLoadMisses(d: Buffer): boolean {
    if (!isElf(d) || d.length < 52 || d[4] !== 1 || d[5] !== 1) {
        return false;
    }
    try {
        const { programs, sections } = readTables(d);
        const loads = programs.filter(p => p.type === 1 && p.memsz > 0);
        return sections.some(s => (s.flags & 2) && s.type !== 8 && s.size
            && !loads.some(p => p.vaddr <= s.addr && s.addr + s.size <= p.vaddr + p.memsz));
    } catch {
        return false;
    }
}

/** Whether a 32-bit little-endian ELF defines this symbol (e.g. _SEGGER_RTT: RTT linked in) */
export function elfHasSymbol(d: Buffer, name: string): boolean {
    if (!isElf(d) || d.length < 52 || d[4] !== 1 || d[5] !== 1) {
        return false;
    }
    try {
        const shoff = d.readUInt32LE(32);
        const shentsize = d.readUInt16LE(46);
        const shnum = d.readUInt16LE(48);
        const wanted = Buffer.from(name + '\0', 'latin1');
        for (let i = 0; i < shnum; i++) {
            const o = shoff + i * shentsize;
            if (d.readUInt32LE(o + 4) !== 2) {
                continue;  // Not SHT_SYMTAB
            }
            const offset = d.readUInt32LE(o + 16);
            const size = d.readUInt32LE(o + 20);
            const link = d.readUInt32LE(o + 24);
            const strtab = d.readUInt32LE(shoff + link * shentsize + 16);
            for (let s = offset + 16; s + 16 <= offset + size; s += 16) {
                const nameOffset = d.readUInt32LE(s);
                const shndx = d.readUInt16LE(s + 14);
                if (nameOffset && shndx !== 0 && d.compare(wanted, 0, wanted.length, strtab + nameOffset, strtab + nameOffset + wanted.length) === 0) {
                    return true;
                }
            }
        }
    } catch {
        // Damaged: as if not there
    }
    return false;
}

export function needsAddress(file: string): boolean {
    return path.extname(file).toLowerCase() === '.bin';
}

/** Loads an image: segments by address, adjacent ones merged */
export function loadImage(file: string, binAddress?: number): Segment[] {
    const name = path.basename(file);
    const data = fs.readFileSync(file);
    if (needsAddress(file)) {
        if (binAddress === undefined) {
            throw new ImageError(`${name}: a .bin file has no address`);
        }
        if (data.length === 0) {
            throw new ImageError(`${name} is empty`);
        }
        return [{ addr: binAddress, data }];
    }
    if (isElf(data)) {
        return elfLoadSegments(data, name);
    }
    if (ELF_EXTENSIONS.includes(path.extname(file).toLowerCase())) {
        throw new ImageError(`${name} is not an ELF file (old TI .out files are COFF: have the IDE write a .hex too)`);
    }
    const segments = parseIntelHex(data.toString('latin1'), name);
    if (segments.length === 0) {
        throw new ImageError(`${name} has no data`);
    }
    return segments;
}

/**
 * The build's own hex when it is as new as the ELF: hex files come from the
 * toolchain itself and are the most reliable. An older one is from another
 * build, so the ELF is parsed instead.
 */
export function preferHex(file: string): string {
    let elfStat: fs.Stats;
    try {
        elfStat = fs.statSync(file);
        const head = Buffer.alloc(4);
        const fd = fs.openSync(file, 'r');
        try {
            fs.readSync(fd, head, 0, 4, 0);
        } finally {
            fs.closeSync(fd);
        }
        if (!isElf(head)) {
            return file;
        }
    } catch {
        return file;
    }
    const stem = file.slice(0, file.length - path.extname(file).length);
    for (const ext of ['.hex', '.HEX', '.ihex']) {
        try {
            const hexStat = fs.statSync(stem + ext);
            if (elfStat.mtimeMs - hexStat.mtimeMs <= 2000) {
                return stem + ext;
            }
            return file;
        } catch {
            // No such file
        }
    }
    return file;
}

/** The ELF next to an image (for symbols and source lines), if any */
export function elfOf(file: string): string | undefined {
    const ext = path.extname(file).toLowerCase();
    if (ELF_EXTENSIONS.includes(ext)) {
        return file;
    }
    const stem = file.slice(0, file.length - path.extname(file).length);
    for (const e of ELF_EXTENSIONS) {
        if (fs.existsSync(stem + e)) {
            return stem + e;
        }
    }
    return undefined;
}

export function imageSize(segments: Segment[]): number {
    return segments.reduce((n, s) => n + s.data.length, 0);
}
