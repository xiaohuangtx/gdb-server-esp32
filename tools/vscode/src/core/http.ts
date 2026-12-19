/**
 * The debugger's admin HTTP API (docs/http-api.md). No keep-alive: the device
 * keeps at most 5 HTTP connections open, an idle one would hold a slot.
 */
import * as http from 'http';

/** Network failure: connection refused, timeout, no route */
export class Unreachable extends Error {
    /**
     * notSent: no connection was made, so the request surely did not run on the device (safe to retry).
     * code: the system's error code (ECONNREFUSED…); timeoutS: no answer in that many seconds
     */
    constructor(message: string, readonly notSent = false, readonly code?: string, readonly timeoutS?: number) {
        super(message);
        this.name = 'Unreachable';
    }
}

/** The device answered with an error status; message is the device's (Chinese) reason */
export class HttpError extends Error {
    constructor(readonly status: number, message: string) {
        super(message);
        this.name = 'HttpError';
    }
}

/** 401: an admin password is set and the one we sent (if any) is not it */
export class AuthRequired extends HttpError {
    constructor() {
        super(401, 'Unauthorized');
        this.name = 'AuthRequired';
    }
}

export interface HttpResponse {
    status: number;
    headers: http.IncomingHttpHeaders;
    body: Buffer;
}

export interface RequestOptions {
    body?: Buffer | object;
    contentType?: string;
    timeoutMs?: number;
}

export function basicAuth(password: string): string {
    return 'Basic ' + Buffer.from('admin:' + password, 'utf8').toString('base64');
}

export function hostHeader(address: string, port: number): string {
    const host = address.includes(':') ? `[${address}]` : address;
    return port === 80 ? host : `${host}:${port}`;
}

export class DeviceHttp {
    constructor(readonly address: string, readonly port: number, public password?: string) {}

    get base(): string {
        return 'http://' + hostHeader(this.address, this.port);
    }

    /** Any status comes back; only network failures throw (Unreachable) */
    request(method: string, path: string, options: RequestOptions = {}): Promise<HttpResponse> {
        let body: Buffer | undefined;
        let contentType = options.contentType;
        if (Buffer.isBuffer(options.body)) {
            body = options.body;
            contentType ??= 'application/octet-stream';
        } else if (options.body !== undefined) {
            body = Buffer.from(JSON.stringify(options.body), 'utf8');
            contentType ??= 'application/json';
        }
        const headers: http.OutgoingHttpHeaders = { Host: hostHeader(this.address, this.port), Connection: 'close' };
        if (body !== undefined) {
            headers['Content-Type'] = contentType;
            headers['Content-Length'] = body.length;
        }
        if (this.password) {
            headers.Authorization = basicAuth(this.password);
        }
        const timeoutMs = options.timeoutMs ?? 10000;
        return new Promise((resolve, reject) => {
            const req = http.request({
                host: this.address, port: this.port, path, method, headers, agent: false,
            }, res => {
                const chunks: Buffer[] = [];
                res.on('data', (chunk: Buffer) => chunks.push(chunk));
                res.on('end', () => resolve({ status: res.statusCode ?? 0, headers: res.headers, body: Buffer.concat(chunks) }));
                res.on('error', error => reject(new Unreachable(error.message, false, (error as NodeJS.ErrnoException).code)));
            });
            let connected = false;
            req.on('socket', socket => {
                if (!socket.connecting) {
                    connected = true;
                }
                socket.once('connect', () => {
                    connected = true;
                });
            });
            let timedOut = false;
            req.setTimeout(timeoutMs, () => {
                timedOut = true;
                req.destroy(new Error(`no answer in ${Math.round(timeoutMs / 1000)} s`));
            });
            req.on('error', error => reject(new Unreachable(error.message, !connected, (error as NodeJS.ErrnoException).code,
                timedOut ? Math.round(timeoutMs / 1000) : undefined)));
            req.end(body);
        });
    }

    /** JSON in, JSON out; errors as HttpError / AuthRequired / Unreachable */
    async call<T = any>(method: string, path: string, body?: Buffer | object, timeoutMs?: number): Promise<T> {
        const res = await this.request(method, path, { body, timeoutMs });
        return parseJson<T>(res);
    }

    get<T = any>(path: string, timeoutMs?: number): Promise<T> {
        return this.call<T>('GET', path, undefined, timeoutMs);
    }

    post<T = any>(path: string, body: Buffer | object = {}, timeoutMs?: number): Promise<T> {
        return this.call<T>('POST', path, body, timeoutMs);
    }
}

export function parseJson<T>(res: HttpResponse): T {
    if (res.status === 401) {
        throw new AuthRequired();
    }
    const text = res.body.toString('utf8');
    let data: any;
    try {
        data = text ? JSON.parse(text) : {};
    } catch {
        if (res.status >= 400) {
            throw new HttpError(res.status, text.trim() || `HTTP ${res.status}`);
        }
        throw new HttpError(res.status, `not JSON: ${text.slice(0, 80)}`);
    }
    if (res.status >= 400) {
        throw new HttpError(res.status, (data && typeof data.error === 'string') ? data.error : `HTTP ${res.status}`);
    }
    return data as T;
}

