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
