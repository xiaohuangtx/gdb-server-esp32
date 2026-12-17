/**
 * A small mDNS client (RFC 6762 one-shot queries), as tools/keil/src/mdns.cc:
 * finds the debuggers on the local network and resolves ".local" names where
 * the system cannot (some Windows PCs, Linux without nss-mdns).
 *
 * Queries go out on every IPv4 interface (VPN and virtual adapters would
 * otherwise swallow them) from an ephemeral port, so responders answer to
 * that port directly (legacy unicast); nothing binds 5353.
 */
import * as dgram from 'dgram';
import * as os from 'os';

export const GDB_SERVICE = '_gdbserver._tcp.local';

const TYPE_A = 1;
const TYPE_PTR = 12;
const TYPE_SRV = 33;
const CLASS_IN_UNICAST = 0x8001;
const TICK_MS = 250;

export interface MdnsTarget {
    address: string;
    port: number;
    allInterfaces: boolean;
}

export interface FoundDevice {
    instance: string;  // e.g. "GDB-1A2B3C"
    host: string;      // e.g. "gdb-1a2b3c.local"
    address: string;   // IPv4
    port: number;      // GDB port
}

/** The mDNS group; GDBESP32_MDNS=<ip>:<port> points it elsewhere (tests) */
export function defaultTarget(): MdnsTarget {
    const override = process.env.GDBESP32_MDNS;
    if (override) {
        const colon = override.lastIndexOf(':');
        if (colon > 0) {
            return { address: override.slice(0, colon), port: Number(override.slice(colon + 1)), allInterfaces: false };
        }
    }
    return { address: '224.0.0.251', port: 5353, allInterfaces: true };
}

function key(name: string): string {
    return name.toLowerCase().replace(/\.+$/, '');
}

export function buildQuery(name: string, type: number): Buffer {
    const parts: Buffer[] = [Buffer.from([0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0])];
    for (const label of key(name).split('.')) {
        const bytes = Buffer.from(label, 'utf8').subarray(0, 63);
        parts.push(Buffer.from([bytes.length]), bytes);
    }
    const tail = Buffer.alloc(5);
    tail.writeUInt16BE(type, 1);
    tail.writeUInt16BE(CLASS_IN_UNICAST, 3);
    parts.push(tail);
    return Buffer.concat(parts);
}

export interface DnsRecord {
    name: string;    // Lower case, without the trailing dot
    type: number;
    target?: string; // PTR: instance; SRV: host (as sent)
    port?: number;   // SRV
    address?: string; // A
}

function readName(data: Buffer, offset: number): [string[], number] {
    const labels: string[] = [];
    let pos = offset;
    let end = 0;
    let jumps = 0;
    for (;;) {
        if (pos >= data.length) {
            throw new Error('truncated');
        }
        const length = data[pos];
        if ((length & 0xc0) === 0xc0) {
            if (pos + 1 >= data.length || ++jumps > 32) {
                throw new Error('bad pointer');
            }
            if (end === 0) {
                end = pos + 2;
            }
            pos = ((length & 0x3f) << 8) | data[pos + 1];
            continue;
        }
        if (length === 0) {
            return [labels, end !== 0 ? end : pos + 1];
        }
        if (pos + 1 + length > data.length) {
            throw new Error('truncated');
        }
        labels.push(data.toString('utf8', pos + 1, pos + 1 + length));
        pos += 1 + length;
    }
}

/** The records of a response; [] for a query or a broken packet */
export function parseResponse(data: Buffer): DnsRecord[] {
    const records: DnsRecord[] = [];
    try {
        if (data.length < 12 || (data.readUInt16BE(2) & 0x8000) === 0) {
            return records;
        }
        const questions = data.readUInt16BE(4);
        const total = data.readUInt16BE(6) + data.readUInt16BE(8) + data.readUInt16BE(10);
        let pos = 12;
        for (let i = 0; i < questions; i++) {
            pos = readName(data, pos)[1] + 4;
        }
        for (let i = 0; i < total; i++) {
            const [labels, next] = readName(data, pos);
            pos = next;
            const type = data.readUInt16BE(pos);
            const length = data.readUInt16BE(pos + 8);
            pos += 10;
            if (pos + length > data.length) {
                break;
            }
            const record: DnsRecord = { name: key(labels.join('.')), type };
            if (type === TYPE_PTR) {
                record.target = readName(data, pos)[0].join('.');
            } else if (type === TYPE_SRV && length >= 6) {
                record.port = data.readUInt16BE(pos + 4);
                record.target = readName(data, pos + 6)[0].join('.');
            } else if (type === TYPE_A && length === 4) {
                record.address = `${data[pos]}.${data[pos + 1]}.${data[pos + 2]}.${data[pos + 3]}`;
            }
            records.push(record);
            pos += length;
        }
    } catch {
        // What was parsed before the damage
    }
    return records;
}

/** IPv4 addresses of the interfaces that are up (not loopback) */
function localAddresses(): string[] {
    const out: string[] = [];
    for (const list of Object.values(os.networkInterfaces())) {
        for (const item of list ?? []) {
            if (item.family === 'IPv4' && !item.internal) {
                out.push(item.address);
            }
        }
    }
    return out;
}

class Querier {
    private sockets: dgram.Socket[] = [];

    constructor(private readonly target: MdnsTarget, private readonly onPacket: (data: Buffer, source: string) => void) {}

    async open(): Promise<void> {
        const locals = this.target.allInterfaces ? localAddresses() : [];
        await Promise.all(locals.map(local => this.openOne(local)));
        if (this.sockets.length === 0) {
            await this.openOne(undefined);
        }
    }

    private openOne(local: string | undefined): Promise<void> {
        return new Promise(resolve => {
            const socket = dgram.createSocket({ type: 'udp4', reuseAddr: false });
            socket.on('error', () => {
                socket.close();
                this.sockets = this.sockets.filter(s => s !== socket);
                resolve();
            });
            socket.on('message', (data, info) => this.onPacket(data, info.address));
            socket.bind({ port: 0, address: local, exclusive: true }, () => {
                try {
                    socket.setMulticastTTL(255);
                    if (local !== undefined) {
                        socket.setMulticastInterface(local);
                    }
                    this.sockets.push(socket);
                } catch {
                    socket.close();
                }
                resolve();
            });
        });
    }

    send(name: string, type: number): void {
        const packet = buildQuery(name, type);
        for (const socket of this.sockets) {
            socket.send(packet, this.target.port, this.target.address, () => undefined);
        }
    }

    close(): void {
        for (const socket of this.sockets) {
            try {
                socket.close();
            } catch {
                // Already closed
            }
        }
        this.sockets = [];
    }
}

const sleep = (ms: number) => new Promise(resolve => setTimeout(resolve, ms));

/**
 * Instances of a service that answer within timeoutMs, sorted by host.
 * onFound is called as soon as one is complete (host and address known).
 */
export async function browse(service: string, timeoutMs: number, onFound?: (device: FoundDevice) => void,
    target: MdnsTarget = defaultTarget(), cancel?: { cancelled: boolean }): Promise<FoundDevice[]> {
    interface Instance { label: string; host: string; port: number; source: string; srvQueries: number; reported: boolean }
    const instances = new Map<string, Instance>();
    const addresses = new Map<string, string>();
    const aQueries = new Map<string, number>();
    const serviceKey = key(service);

    const instance = (name: string): Instance => {
        let found = instances.get(name);
        if (!found) {
            found = { label: '', host: '', port: 0, source: '', srvQueries: 0, reported: false };
            instances.set(name, found);
        }
        return found;
    };
    const device = (item: Instance): FoundDevice => ({
        instance: item.label, host: item.host, port: item.port,
        // Without an address record: the responder's own address
        address: addresses.get(key(item.host)) ?? item.source,
    });
    const report = () => {
        for (const item of instances.values()) {
            if (!item.reported && item.host && addresses.has(key(item.host))) {
                item.reported = true;
                onFound?.(device(item));
            }
        }
    };

    const querier = new Querier(target, (data, source) => {
        for (const record of parseResponse(data)) {
            if (record.type === TYPE_PTR && record.name === serviceKey && record.target) {
                const item = instance(key(record.target));
                item.label = record.target.split('.')[0];
                item.source = source;
            } else if (record.type === TYPE_SRV && record.name.endsWith('.' + serviceKey) && record.target) {
                const item = instance(record.name);
                if (!item.label) {
                    item.label = record.name.slice(0, record.name.length - serviceKey.length - 1);
                }
                item.host = record.target.replace(/\.+$/, '');
                item.port = record.port ?? 0;
                item.source = source;
            } else if (record.type === TYPE_A && record.address) {
                addresses.set(record.name, record.address);
            }
        }
        report();
    });
    await querier.open();
    const start = Date.now();
    let ptrQueries = 0;
    try {
        while (Date.now() - start < timeoutMs && !cancel?.cancelled) {
            // The browse query twice (a lost datagram), then what is missing
            if (ptrQueries < 2 && (ptrQueries === 0 || Date.now() - start >= timeoutMs / 3)) {
                querier.send(service, TYPE_PTR);
                ptrQueries++;
            }
            for (const [name, item] of instances) {
                if (!item.host && item.srvQueries < 2) {
                    querier.send(name, TYPE_SRV);
                    item.srvQueries++;
                } else if (item.host && !addresses.has(key(item.host))) {
                    const asked = aQueries.get(key(item.host)) ?? 0;
                    if (asked < 2) {
                        querier.send(item.host, TYPE_A);
                        aQueries.set(key(item.host), asked + 1);
                    }
                }
            }
            await sleep(Math.min(TICK_MS, Math.max(0, timeoutMs - (Date.now() - start))));
        }
    } finally {
        querier.close();
    }
    const devices: FoundDevice[] = [];
    for (const item of instances.values()) {
        if (!item.host && !item.source) {
            continue;
        }
        const found = device(item);
        if (!item.reported && found.address) {
            onFound?.(found);
        }
        devices.push(found);
    }
    devices.sort((a, b) => (a.host + a.instance).toLowerCase().localeCompare((b.host + b.instance).toLowerCase()));
    return devices;
}

/** IPv4 address of a ".local" host, undefined when nobody answers */
export async function resolve(host: string, timeoutMs: number, target: MdnsTarget = defaultTarget()): Promise<string | undefined> {
    const wanted = key(host);
    let found: string | undefined;
    const querier = new Querier(target, data => {
        for (const record of parseResponse(data)) {
            if (record.type === TYPE_A && record.address && record.name === wanted) {
                found = record.address;
            }
        }
    });
    await querier.open();
    const start = Date.now();
    try {
        querier.send(host, TYPE_A);
        let repeated = false;
        while (found === undefined && Date.now() - start < timeoutMs) {
            if (!repeated && Date.now() - start >= timeoutMs / 3) {
                querier.send(host, TYPE_A);
                repeated = true;
            }
            await sleep(20);
        }
    } finally {
        querier.close();
    }
    return found;
}

export function isLocalName(host: string): boolean {
    return key(host).endsWith('.local');
}
