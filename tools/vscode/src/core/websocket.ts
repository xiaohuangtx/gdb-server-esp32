/**
 * A minimal WebSocket client (RFC 6455) for the device's /api/events: text
 * frames in and out, ping / pong, close. Written here because the handshake
 * needs our own Origin and Authorization headers, and the extension has no
 * runtime dependencies.
 */
import * as crypto from 'crypto';
import { EventEmitter } from 'events';
import * as net from 'net';

const GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';
const MAX_MESSAGE = 1 << 20;

export class HandshakeError extends Error {
    constructor(readonly status: number, message: string) {
        super(message);
        this.name = 'HandshakeError';
    }
}

export interface WebSocketOptions {
    address: string;
    port: number;
    path: string;
    headers?: Record<string, string>;
    timeoutMs?: number;
}

/** Events: 'message' (text: string), 'close' () — once, whatever the cause */
export class SimpleWebSocket extends EventEmitter {
    private buffer = Buffer.alloc(0);
    private fragments: Buffer[] = [];
    private closed = false;

    private constructor(private readonly socket: net.Socket) {
        super();
    }

    static connect(options: WebSocketOptions): Promise<SimpleWebSocket> {
        return new Promise((resolve, reject) => {
            const socket = net.connect({ host: options.address, port: options.port });
            const key = crypto.randomBytes(16).toString('base64');
            let head = Buffer.alloc(0);
            let done = false;
            const fail = (error: Error) => {
                if (!done) {
                    done = true;
                    socket.destroy();
                    reject(error);
                }
            };
            socket.setTimeout(options.timeoutMs ?? 5000, () => fail(new Error('handshake timed out')));
            socket.on('error', fail);
            socket.on('close', () => fail(new Error('connection closed during the handshake')));
            socket.on('connect', () => {
                const lines = [
                    `GET ${options.path} HTTP/1.1`,
                    'Upgrade: websocket',
                    'Connection: Upgrade',
                    `Sec-WebSocket-Key: ${key}`,
                    'Sec-WebSocket-Version: 13',
                ];
                for (const [name, value] of Object.entries(options.headers ?? {})) {
                    lines.push(`${name}: ${value}`);
                }
                socket.write(lines.join('\r\n') + '\r\n\r\n');
            });
            const onData = (chunk: Buffer) => {
                head = Buffer.concat([head, chunk]);
                const end = head.indexOf('\r\n\r\n');
                if (end < 0) {
                    if (head.length > 16384) {
                        fail(new Error('handshake answer too long'));
                    }
                    return;
                }
                const text = head.subarray(0, end).toString('latin1');
                const status = Number(/^HTTP\/1\.[01] (\d{3})/.exec(text)?.[1] ?? 0);
                if (status !== 101) {
                    fail(new HandshakeError(status, `HTTP ${status || '?'}`));
                    return;
                }
                const accept = /\r\nsec-websocket-accept:\s*(\S+)/i.exec(text)?.[1];
                const expected = crypto.createHash('sha1').update(key + GUID).digest('base64');
                if (accept !== expected) {
                    fail(new Error('bad Sec-WebSocket-Accept'));
                    return;
                }
                done = true;
                socket.removeListener('data', onData);
                socket.removeAllListeners('error');
                socket.removeAllListeners('close');
                socket.removeAllListeners('timeout');
                socket.setTimeout(0);
                const ws = new SimpleWebSocket(socket);
                socket.on('data', data => ws.onData(data));
                socket.on('error', () => ws.finish());
                socket.on('close', () => ws.finish());
                resolve(ws);
                const rest = head.subarray(end + 4);
                if (rest.length) {
                    // After the caller's await has run and attached its listeners
                    setImmediate(() => ws.onData(rest));
                }
            };
            socket.on('data', onData);
        });
    }

    send(text: string): void {
        this.sendFrame(0x1, Buffer.from(text, 'utf8'));
    }

    /** Closed already: 'close' was emitted (or is about to be) */
    get isClosed(): boolean {
        return this.closed;
    }

    close(): void {
        if (!this.closed) {
            // The close frame goes out first; the socket is dropped if the other side does not close
            this.sendFrame(0x8, Buffer.alloc(0));
            this.socket.end();
            setTimeout(() => this.socket.destroy(), 1000).unref();
            this.finish(false);
        }
    }

    private finish(destroy = true): void {
        if (!this.closed) {
            this.closed = true;
            if (destroy) {
                this.socket.destroy();
            }
            this.emit('close');
        }
    }

    private sendFrame(opcode: number, payload: Buffer): void {
        if (this.closed) {
            return;
        }
        const mask = crypto.randomBytes(4);
        let header: Buffer;
        if (payload.length < 126) {
            header = Buffer.from([0x80 | opcode, 0x80 | payload.length]);
        } else if (payload.length < 65536) {
            header = Buffer.alloc(4);
            header[0] = 0x80 | opcode;
            header[1] = 0x80 | 126;
            header.writeUInt16BE(payload.length, 2);
        } else {
            header = Buffer.alloc(10);
            header[0] = 0x80 | opcode;
            header[1] = 0x80 | 127;
            header.writeBigUInt64BE(BigInt(payload.length), 2);
        }
        const masked = Buffer.alloc(payload.length);
        for (let i = 0; i < payload.length; i++) {
            masked[i] = payload[i] ^ mask[i & 3];
        }
        this.socket.write(Buffer.concat([header, mask, masked]));
    }

    private onData(chunk: Buffer): void {
        this.buffer = Buffer.concat([this.buffer, chunk]);
        for (;;) {
            if (this.buffer.length < 2) {
                return;
            }
            const fin = (this.buffer[0] & 0x80) !== 0;
            const opcode = this.buffer[0] & 0x0f;
            const masked = (this.buffer[1] & 0x80) !== 0;
            let length = this.buffer[1] & 0x7f;
            let offset = 2;
            if (length === 126) {
                if (this.buffer.length < 4) {
                    return;
                }
                length = this.buffer.readUInt16BE(2);
                offset = 4;
            } else if (length === 127) {
                if (this.buffer.length < 10) {
                    return;
                }
                const big = this.buffer.readBigUInt64BE(2);
                if (big > BigInt(MAX_MESSAGE)) {
                    this.finish();
                    return;
                }
                length = Number(big);
                offset = 10;
            }
            const maskOffset = offset;
            if (masked) {
                offset += 4;
            }
            if (this.buffer.length < offset + length) {
                return;
            }
            const payload = Buffer.from(this.buffer.subarray(offset, offset + length));
            if (masked) {
                for (let i = 0; i < payload.length; i++) {
                    payload[i] ^= this.buffer[maskOffset + (i & 3)];
                }
            }
            this.buffer = this.buffer.subarray(offset + length);
            this.onFrame(fin, opcode, payload);
            if (this.closed) {
                return;
            }
        }
    }

    private onFrame(fin: boolean, opcode: number, payload: Buffer): void {
        switch (opcode) {
            case 0x0:  // Continuation
            case 0x1:  // Text
            case 0x2:  // Binary
                this.fragments.push(payload);
                if (this.fragments.reduce((n, b) => n + b.length, 0) > MAX_MESSAGE) {
                    this.finish();
                    return;
                }
                if (fin) {
                    const message = Buffer.concat(this.fragments).toString('utf8');
                    this.fragments = [];
                    this.emit('message', message);
                }
                break;
            case 0x8:
                this.close();
                break;
            case 0x9:
                this.sendFrame(0xa, payload);
                break;
            default:
                break;  // Pong, reserved
        }
    }
}
