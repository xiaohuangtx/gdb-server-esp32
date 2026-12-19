/**
 * Turns the bytes of the RTT (19021) and serial (19022) ports into terminal
 * text: CR LF line ends, optional timestamps, RTT virtual terminals (0xFF and
 * the terminal's id, as SEGGER_RTT_SetTerminal() sends) marked "1> " at the
 * start of their lines like the admin page's "All" view, or a hex dump.
 */
import { StringDecoder } from 'string_decoder';

export interface FormatOptions {
    rtt: boolean;          // Handle the 0xFF terminal switches
    timestamps: boolean;
    hex: boolean;
    gapMs?: number;        // Hex: a pause this long starts a new line (a new packet)
    now?: () => number;
}

const DIM = '\x1b[2m';
const RESET = '\x1b[0m';
const HEX_PER_LINE = 16;

export function timestamp(ms: number): string {
    const d = new Date(ms);
    const p = (n: number, w = 2) => String(n).padStart(w, '0');
    return `${p(d.getHours())}:${p(d.getMinutes())}:${p(d.getSeconds())}.${p(d.getMilliseconds(), 3)}`;
}

export class OutputFormatter {
    /** Nothing written on the current line yet */
    atLineStart = true;
    private decoder = new StringDecoder('utf8');
    private terminal = 0;
    private pendingSwitch = false;  // A 0xFF ended the last chunk
    private lastCR = false;
    private hexColumn = 0;
    private lastData = 0;

    constructor(public options: FormatOptions) {}

    private now(): number {
        return this.options.now ? this.options.now() : Date.now();
    }

    private prefix(): string {
        let out = '';
        if (this.options.timestamps) {
            out += `${DIM}[${timestamp(this.now())}]${RESET} `;
        }
        if (this.options.rtt && this.terminal !== 0 && !this.options.hex) {
            out += `${DIM}${this.terminal.toString(16).toUpperCase()}>${RESET} `;
        }
        return out;
    }

    /** Ends the current line if something is on it */
    newLine(): string {
        if (this.atLineStart) {
            return '';
        }
        this.atLineStart = true;
        this.hexColumn = 0;
        this.lastCR = false;
        return '\r\n';
    }

    push(data: Buffer): string {
        const out = this.options.hex ? this.pushHex(data) : this.pushText(data);
        this.lastData = this.now();
        return out;
    }

    private pushHex(data: Buffer): string {
        let out = '';
        const gap = this.options.gapMs ?? 100;
        if (!this.atLineStart && this.lastData && this.now() - this.lastData >= gap) {
            out += this.newLine();
        }
        for (const b of data) {
            if (this.hexColumn === HEX_PER_LINE) {
                out += this.newLine();
            }
            if (this.atLineStart) {
                out += this.prefix();
                this.atLineStart = false;
            }
            out += b.toString(16).toUpperCase().padStart(2, '0') + ' ';
            this.hexColumn++;
        }
        return out;
    }

    private pushText(data: Buffer): string {
        let out = '';
        let start = 0;
        const text = (bytes: Buffer) => this.text(this.decoder.write(bytes));
        for (let i = 0; i < data.length; i++) {
            if (this.pendingSwitch) {
                this.pendingSwitch = false;
                out += this.switchTo(data[i]);
                start = i + 1;
                continue;
            }
            if (this.options.rtt && data[i] === 0xff) {
                out += text(data.subarray(start, i));
                if (i + 1 < data.length) {
                    out += this.switchTo(data[i + 1]);
                    i++;
                } else {
                    this.pendingSwitch = true;
                }
                start = i + 1;
            }
        }
        out += text(data.subarray(start));
        return out;
    }

    private switchTo(id: number): string {
        const ch = String.fromCharCode(id);
        const n = /^[0-9A-Fa-f]$/.test(ch) ? parseInt(ch, 16) : 0;
        if (n === this.terminal) {
            return '';
        }
        // A character left unfinished goes to the terminal it was written to (as U+FFFD), not the next one
        const rest = this.text(this.decoder.end());
        this.terminal = n;
        return rest + this.newLine();
    }

    private text(s: string): string {
        let out = '';
        for (const ch of s) {
            if (ch === '\n') {
                if (this.atLineStart && !this.lastCR) {
                    out += this.prefix();  // An empty line still gets its timestamp
                }
                out += this.lastCR ? '\n' : '\r\n';
                this.atLineStart = true;
                this.lastCR = false;
                continue;
            }
            if (ch === '\r') {
                out += '\r';
                this.lastCR = true;
                continue;
            }
            if (this.lastCR) {
                // A lone CR: back to the start of the same line (progress output); the prefix again, over the old one
                this.lastCR = false;
                if (!this.atLineStart) {
                    out += this.prefix();
                }
            }
            if (this.atLineStart) {
                out += this.prefix();
                this.atLineStart = false;
            }
            out += ch;
        }
        return out;
    }
}

/**
 * Bytes of "05 10" / "05,10" / "0510": groups separated by spaces, commas,
 * colons, dashes or newlines, each read by its own digits, an odd count
 * padded with a leading 0 (as the device's /api/rtt/send "hex" field)
 */
export function parseHexBytes(text: string): Buffer {
    const out: number[] = [];
    for (const group of text.split(/[\s,:\-]+/).filter(Boolean)) {
        let g = group.replace(/^0[xX]/, '');
        if (!/^[0-9a-fA-F]+$/.test(g)) {
            throw new Error(`not hex: "${group}"`);
        }
        if (g.length % 2) {
            g = '0' + g;
        }
        for (let i = 0; i < g.length; i += 2) {
            out.push(parseInt(g.slice(i, i + 2), 16));
        }
    }
    return Buffer.from(out);
}

export const LINE_ENDINGS: Record<string, string> = { lf: '\n', crlf: '\r\n', cr: '\r', none: '' };
