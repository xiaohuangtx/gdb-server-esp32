/**
 * A minimal GDB remote serial protocol client, enough to program the flash the
 * way GDB "load" does (vFlashErase / vFlashWrite / vFlashDone, which the
 * debugger runs incrementally) and to check it with qCRC. See
 * tools/skill/scripts/gdbs.py (class Rsp) for the same in Python.
 *
 * The debugger's port 3333: the first connection controls the target (halts it
 * on connect, lets it run on detach); later ones watch only, unless they send a
 * command that takes over control.
 */
import * as net from 'net';

export class RspError extends Error {
    constructor(message: string) {
        super(message);
        this.name = 'RspError';
    }
}

/** The connection closed (refused by access control, replaced, Wi-Fi lost) */
/** The debugger answered a memory read with an error (no memory there, read protection, no target) */
export class RspReadError extends RspError {
    constructor(message: string) {
        super(message);
        this.name = 'RspReadError';
    }
}

/** The server answered a packet with "" (it does not know it) */
export class RspUnsupported extends RspError {
    constructor(message: string) {
        super(message);
        this.name = 'RspUnsupported';
    }
}

export class RspClosed extends RspError {
    constructor() {
        super('connection closed');
        this.name = 'RspClosed';
    }
}

export interface FlashRegion {
    start: number;
    length: number;
    blockSize: number;
}

export function checksum(payload: Buffer): number {
    let sum = 0;
    for (const b of payload) {
        sum = (sum + b) & 0xff;
    }
    return sum;
}

/** Binary data in a packet: # $ } * become } and the byte xor 0x20 */
export function escapeBinary(data: Buffer): Buffer {
    let extra = 0;
    for (const b of data) {
        if (b === 0x23 || b === 0x24 || b === 0x7d || b === 0x2a) {
            extra++;
        }
    }
    if (extra === 0) {
        return data;
    }
    const out = Buffer.alloc(data.length + extra);
    let j = 0;
    for (const b of data) {
        if (b === 0x23 || b === 0x24 || b === 0x7d || b === 0x2a) {
            out[j++] = 0x7d;
            out[j++] = b ^ 0x20;
        } else {
            out[j++] = b;
        }
    }
    return out;
}

function unescape(data: Buffer): Buffer {
    if (!data.includes(0x7d)) {
        return data;
    }
    const out: number[] = [];
    for (let i = 0; i < data.length; i++) {
        if (data[i] === 0x7d && i + 1 < data.length) {
            out.push(data[++i] ^ 0x20);
        } else {
            out.push(data[i]);
        }
    }
    return Buffer.from(out);
}

/** CRC-32 as GDB's qCRC (polynomial 0x04C11DB7, MSB first, no final xor) */
const CRC_TABLE = (() => {
    const table = new Uint32Array(256);
    for (let i = 0; i < 256; i++) {
        let crc = i << 24;
        for (let j = 0; j < 8; j++) {
            crc = (crc & 0x80000000) ? ((crc << 1) ^ 0x04c11db7) : (crc << 1);
        }
        table[i] = crc >>> 0;
    }
    return table;
})();

export function gdbCrc32(data: Uint8Array, crc = 0xffffffff): number {
    for (const b of data) {
        crc = ((crc << 8) ^ CRC_TABLE[((crc >>> 24) ^ b) & 0xff]) >>> 0;
    }
    return crc >>> 0;
}

export class RspClient {
    features = '';
    packetSize = 4096;
    /** A watch connection (another one controls the target) */
    watcher = false;
    /** Another connection (an IDE, most likely) controls the target */
    otherControl = false;

    private buffer = Buffer.alloc(0);
    private ack = true;
    private packets: Buffer[] = [];
    private waiting: ((packet: Buffer | undefined) => void) | undefined;
    private closed = false;

    private constructor(private readonly socket: net.Socket) {
        socket.setNoDelay(true);
        socket.on('data', chunk => this.onData(chunk));
        socket.on('error', () => this.onClose());
        socket.on('close', () => this.onClose());
    }

    /** Connects and negotiates; watch asks for a watch connection (no halt) */
    static async connect(address: string, port: number, options: { watch?: boolean; timeoutMs?: number } = {}): Promise<RspClient> {
        const timeoutMs = options.timeoutMs ?? 10000;
        const socket = await new Promise<net.Socket>((resolve, reject) => {
            const s = net.connect({ host: address, port });
            const timer = setTimeout(() => {
                s.destroy();
                reject(new RspError(`no connection in ${timeoutMs / 1000} s`));
            }, timeoutMs);
            s.once('connect', () => {
                clearTimeout(timer);
                resolve(s);
            });
            s.once('error', error => {
                clearTimeout(timer);
                reject(new RspError(error.message));
            });
        });
        const client = new RspClient(socket);
        try {
            const features = (await client.command('qSupported:multiprocess-;xmlRegisters=arm' +
                (options.watch ? ';gdbs-watch+' : ''), timeoutMs)).toString('latin1');
            client.features = features;
            client.otherControl = features.includes('gdbs-control=1');
            const size = /PacketSize=([0-9a-fA-F]+)/.exec(features);
            if (size) {
                client.packetSize = parseInt(size[1], 16);
            }
            if (features.includes('QStartNoAckMode+') && (await client.command('QStartNoAckMode', timeoutMs)).toString() === 'OK') {
                client.ack = false;
            }
            // A watch connection answers "?" with S05, the controlling one with T.. (the halt reason)
            client.watcher = (await client.command('?', timeoutMs)).toString().startsWith('S');
        } catch (error) {
            client.destroy();
            throw error;
        }
        return client;
    }

    private onData(chunk: Buffer): void {
        this.buffer = Buffer.concat([this.buffer, chunk]);
        for (;;) {
            const start = this.buffer.indexOf(0x24);  // $
            if (start < 0) {
                this.buffer = Buffer.alloc(0);  // + / - acknowledgements
                return;
            }
            const hash = this.buffer.indexOf(0x23, start);  // #
            if (hash < 0 || this.buffer.length < hash + 3) {
                this.buffer = this.buffer.subarray(start);
                return;
            }
            const payload = unescape(Buffer.from(this.buffer.subarray(start + 1, hash)));
            this.buffer = this.buffer.subarray(hash + 3);
            if (this.ack) {
                this.socket.write('+');
            }
            if (this.waiting) {
                const waiting = this.waiting;
                this.waiting = undefined;
                waiting(payload);
            } else {
                this.packets.push(payload);
            }
        }
    }

    private onClose(): void {
        if (!this.closed) {
            this.closed = true;
            const waiting = this.waiting;
            this.waiting = undefined;
            waiting?.(undefined);
        }
    }

    private send(payload: Buffer): void {
        if (this.closed) {
            throw new RspClosed();
        }
        const sum = checksum(payload).toString(16).padStart(2, '0');
        this.socket.write(Buffer.concat([Buffer.from('$'), payload, Buffer.from('#' + sum)]));
    }

    private receive(timeoutMs: number): Promise<Buffer> {
        const queued = this.packets.shift();
        if (queued) {
            return Promise.resolve(queued);
        }
        if (this.closed) {
            return Promise.reject(new RspClosed());
        }
        return new Promise((resolve, reject) => {
            const timer = setTimeout(() => {
                this.waiting = undefined;
                // A late answer would be taken for the next command's: the connection is done
                this.destroy();
                reject(new RspError(`no answer from the debugger in ${Math.round(timeoutMs / 1000)} s`));
            }, timeoutMs);
            this.waiting = packet => {
                clearTimeout(timer);
                if (packet === undefined) {
                    reject(new RspClosed());
                } else {
                    resolve(packet);
                }
            };
        });
    }

    /** Sends a packet and returns the answer; console output (O...) goes to output */
    async command(payload: string | Buffer, timeoutMs = 10000, output?: string[]): Promise<Buffer> {
        this.send(typeof payload === 'string' ? Buffer.from(payload, 'latin1') : payload);
        for (;;) {
            const answer = await this.receive(timeoutMs);
            if (output && answer.length > 1 && answer[0] === 0x4f && answer.toString() !== 'OK') {
                output.push(Buffer.from(answer.subarray(1).toString(), 'hex').toString('utf8'));
                continue;
            }
            return answer;
        }
    }

    async monitor(text: string, timeoutMs = 30000): Promise<string> {
        const output: string[] = [];
        const answer = (await this.command('qRcmd,' + Buffer.from(text, 'utf8').toString('hex'), timeoutMs, output)).toString();
        if (answer !== 'OK') {
            throw new RspError(`monitor ${text}: ${answer || 'no answer'}${output.length ? ' (' + output.join('').trim() + ')' : ''}`);
        }
        return output.join('');
    }

    /** Memory; throws when the target does not answer (read protection, no target) */
    async read(addr: number, length: number): Promise<Buffer> {
        const parts: Buffer[] = [];
        let done = 0;
        const chunk = Math.max(64, Math.floor((this.packetSize - 4) / 2));
        while (done < length) {
            const n = Math.min(chunk, length - done);
            const answer = (await this.command(`m${(addr + done).toString(16)},${n.toString(16)}`)).toString();
            if (!answer || answer.startsWith('E') || !/^[0-9a-fA-F]*$/.test(answer)) {
                throw new RspReadError(`read 0x${(addr + done).toString(16).padStart(8, '0')} failed`);
            }
            const data = Buffer.from(answer, 'hex');
            if (data.length === 0) {
                throw new RspReadError(`read 0x${(addr + done).toString(16).padStart(8, '0')} failed`);
            }
            parts.push(data);
            done += data.length;
        }
        return Buffer.concat(parts);
    }

    async crc(addr: number, length: number, timeoutMs = 60000): Promise<number> {
        const answer = (await this.command(`qCRC:${addr.toString(16)},${length.toString(16)}`, timeoutMs)).toString();
        if (answer === '') {
            throw new RspUnsupported('qCRC is not supported');
        }
        if (!answer.startsWith('C')) {
            throw new RspError(`qCRC 0x${addr.toString(16).padStart(8, '0')} failed: ${answer}`);
        }
        return parseInt(answer.slice(1), 16) >>> 0;
    }

    async xfer(object: string): Promise<string> {
        let data = '';
        for (;;) {
            const answer = (await this.command(`qXfer:${object}:read::${data.length.toString(16)},800`)).toString('latin1');
            if (!answer || (answer[0] !== 'm' && answer[0] !== 'l')) {
                return data;
            }
            data += answer.slice(1);
            if (answer[0] === 'l') {
                return data;
            }
        }
    }

    /** The flash of the target's memory map; [] without a flash driver */
    async flashRegions(): Promise<FlashRegion[]> {
        return parseFlashRegions(await this.xfer('memory-map'));
    }

    /** Detaches (the debugger lets the target run) and closes */
    async close(): Promise<void> {
        if (!this.closed) {
            try {
                await this.command('D', 2000);
            } catch {
                // Gone already
            }
        }
        this.destroy();
    }

    destroy(): void {
        this.socket.destroy();
        this.onClose();
    }
}

export function parseFlashRegions(xml: string): FlashRegion[] {
    const regions: FlashRegion[] = [];
    const pattern = /<memory\s+type="flash"\s+start="0x([0-9a-fA-F]+)"\s+length="0x([0-9a-fA-F]+)"\s*>\s*<property\s+name="blocksize">0x([0-9a-fA-F]+)<\/property>/g;
    for (let m = pattern.exec(xml); m; m = pattern.exec(xml)) {
        regions.push({ start: parseInt(m[1], 16), length: parseInt(m[2], 16), blockSize: parseInt(m[3], 16) });
    }
    return regions;
}
