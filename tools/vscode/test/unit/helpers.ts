/** Test helpers: the fake device (test/fake_device.py) in a child process */
import { ChildProcess, spawn } from 'child_process';
import * as http from 'http';
import * as path from 'path';

export interface FakePorts {
    http: number;
    gdb: number;
    rtt: number;
    uart: number;
    mdns: number;
}

export function python(): string {
    return process.env.PYTHON ?? (process.platform === 'win32' ? 'python' : 'python3');
}

/** The repository's tools/vscode (tests run from out/test/...) */
export const ROOT = path.resolve(__dirname, '..', '..', '..');

export class FakeDevice {
    private constructor(private readonly child: ChildProcess, readonly ports: FakePorts) {}

    static start(password = ''): Promise<FakeDevice> {
        const args = ['-u', path.join(ROOT, 'test', 'fake_device.py')];
        if (password) {
            args.push('--password', password);
        }
        const child = spawn(python(), args, { stdio: ['pipe', 'pipe', 'inherit'] });
        return new Promise((resolve, reject) => {
            let out = '';
            const timer = setTimeout(() => reject(new Error('fake device did not start')), 15000);
            child.on('error', reject);
            child.on('exit', code => reject(new Error(`fake device exited (${code})`)));
            child.stdout!.on('data', (chunk: Buffer) => {
                out += chunk.toString();
                const line = out.indexOf('\n');
                if (line >= 0) {
                    clearTimeout(timer);
                    resolve(new FakeDevice(child, JSON.parse(out.slice(0, line))));
                }
            });
        });
    }

    request(method: string, urlPath: string, body?: object): Promise<any> {
        return new Promise((resolve, reject) => {
            const data = body ? Buffer.from(JSON.stringify(body)) : undefined;
            const req = http.request({
                host: '127.0.0.1', port: this.ports.http, path: urlPath, method, agent: false,
                headers: data ? { 'Content-Type': 'application/json', 'Content-Length': data.length } : {},
            }, res => {
                const chunks: Buffer[] = [];
                res.on('data', c => chunks.push(c));
                res.on('end', () => {
                    const text = Buffer.concat(chunks).toString();
                    try {
                        resolve(JSON.parse(text));
                    } catch {
                        resolve(text);
                    }
                });
            });
            req.on('error', reject);
            req.end(data);
        });
    }

    set(change: object): Promise<any> {
        return this.request('POST', '/test/set', change);
    }

    state(): Promise<any> {
        return this.request('GET', '/test/state');
    }

    async flash(addr: number, size: number): Promise<Buffer> {
        const answer = await this.request('GET', `/test/flash?addr=${addr}&size=${size}`);
        return Buffer.from(answer.hex, 'hex');
    }

    stop(): void {
        this.child.stdin?.end();
        this.child.kill();
    }
}

export async function waitFor<T>(what: string, check: () => Promise<T | undefined> | T | undefined, timeoutMs = 5000): Promise<T> {
    const end = Date.now() + timeoutMs;
    for (;;) {
        const value = await check();
        if (value) {
            return value;
        }
        if (Date.now() > end) {
            throw new Error(`timed out waiting for ${what}`);
        }
        await new Promise(resolve => setTimeout(resolve, 50));
    }
}

/**
 * An ELF laid out as Keil's armlink does: one load segment in the flash with
 * the code and, after it, the RW data's initial values; the RW section
 * itself has the RAM address (0x20000000) only. GDB's "load" would write
 * those initial values to RAM, not to the flash at 0x08000040.
 */
export function keilLikeElf(): { elf: Buffer; code: Buffer; rw: Buffer } {
    const code = Buffer.from(Array.from({ length: 0x40 }, (_, i) => (i * 7 + 1) & 0xff));
    const rw = Buffer.from('0100000010000000002400f4ddccbbaa', 'hex');
    const comment = Buffer.from('Component: Arm Compiler for Embedded 6.22 Tool: armlink [5ee90200]\0', 'latin1');
    const names = Buffer.from('\0ER_IROM1\0RW_IRAM1\0.comment\0.shstrtab\0', 'latin1');
    const name = (n: string) => names.indexOf(Buffer.from(n + '\0', 'latin1'));
    const dataOffset = 0x100;
    const commentOffset = dataOffset + code.length + rw.length;
    const namesOffset = commentOffset + comment.length;
    const shoff = (namesOffset + names.length + 3) & ~3;
    const sections: Array<[number, number, number, number, number, number]> = [  // name, type, flags, addr, offset, size
        [0, 0, 0, 0, 0, 0],
        [name('ER_IROM1'), 1, 6, 0x08000000, dataOffset, code.length],
        [name('RW_IRAM1'), 1, 3, 0x20000000, dataOffset + code.length, rw.length],
        [name('.comment'), 1, 0, 0, commentOffset, comment.length],
        [name('.shstrtab'), 3, 0, 0, namesOffset, names.length],
    ];
    const elf = Buffer.alloc(shoff + sections.length * 40);
    elf.set([0x7f, 0x45, 0x4c, 0x46, 1, 1, 1], 0);
    elf.writeUInt16LE(2, 16);           // EXEC
    elf.writeUInt16LE(40, 18);          // ARM
    elf.writeUInt32LE(1, 20);
    elf.writeUInt32LE(0x08000001, 24);  // Entry (Keil: __main)
    elf.writeUInt32LE(52, 28);          // phoff
    elf.writeUInt32LE(shoff, 32);
    elf.writeUInt16LE(52, 40);
    elf.writeUInt16LE(32, 42);
    elf.writeUInt16LE(1, 44);
    elf.writeUInt16LE(40, 46);
    elf.writeUInt16LE(sections.length, 48);
    elf.writeUInt16LE(sections.length - 1, 50);
    // PT_LOAD: code + initial values, in the flash
    [1, dataOffset, 0x08000000, 0x08000000, code.length + rw.length, code.length + rw.length + 0x20, 7, 8]
        .forEach((v, i) => elf.writeUInt32LE(v, 52 + i * 4));
    code.copy(elf, dataOffset);
    rw.copy(elf, dataOffset + code.length);
    comment.copy(elf, commentOffset);
    names.copy(elf, namesOffset);
    sections.forEach((s, i) => s.forEach((v, j) => elf.writeUInt32LE(v, shoff + i * 40 + j * 4)));
    return { elf, code, rw };
}
