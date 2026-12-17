/** Debugger addresses as users type them (no vscode import: unit-tested) */
import * as net from 'net';

export interface DeviceRef {
    host: string;
    port?: number;  // GDB port, 3333 when not given
}

export function deviceKey(host: string): string {
    return host.trim().toLowerCase().replace(/\.+$/, '');
}

/** "gdb-a1b2c3.local", "192.168.1.50:3333", "[fe80::1]:3333" -> ref */
export function parseDeviceRef(text: string): DeviceRef | undefined {
    const value = text.trim().replace(/^(gdb|tcp|http):\/\//i, '').replace(/\/.*$/, '');
    if (!value) {
        return undefined;
    }
    const v6 = /^\[([^\]]+)\](?::(\d+))?$/.exec(value);
    if (v6) {
        return { host: v6[1], port: v6[2] ? Number(v6[2]) : undefined };
    }
    if (net.isIPv6(value)) {
        return { host: value };
    }
    const m = /^([^:\s]+)(?::(\d+))?$/.exec(value);
    if (!m) {
        return undefined;
    }
    const port = m[2] ? Number(m[2]) : undefined;
    if (port !== undefined && (port < 1 || port > 65535)) {
        return undefined;
    }
    return { host: m[1], port };
}
