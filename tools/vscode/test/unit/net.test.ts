import * as assert from 'assert';
import * as fs from 'fs';
import * as path from 'path';
import { after, before, test } from 'node:test';
import { FlashError, programFlash } from '../../src/core/flash';
import { AuthRequired, DeviceHttp, HttpError, Unreachable } from '../../src/core/http';
import { parseIntelHex } from '../../src/core/image';
import { GDB_SERVICE, browse, resolve } from '../../src/core/mdns';
import { RspClient, RspClosed, RspReadError } from '../../src/core/rsp';
import { HandshakeError, SimpleWebSocket } from '../../src/core/websocket';
import { FakeDevice, ROOT, waitFor } from './helpers';

const FIXTURES = path.join(ROOT, '..', 'skill', 'tests', 'fixtures');
let device: FakeDevice;

before(async () => {
    device = await FakeDevice.start();
});

after(() => device.stop());

const mdnsTarget = () => ({ address: '127.0.0.1', port: device.ports.mdns, allInterfaces: false });

test('mDNS: browse finds the device, resolve gives its address', async () => {
    const reported: string[] = [];
    const found = await browse(GDB_SERVICE, 800, d => reported.push(d.host), mdnsTarget());
    assert.deepStrictEqual(found, [{ instance: 'GDB-TEST01', host: 'gdb-test01.local', address: '127.0.0.1', port: device.ports.gdb }]);
    assert.deepStrictEqual(reported, ['gdb-test01.local']);
    assert.strictEqual(await resolve('gdb-test01.local', 800, mdnsTarget()), '127.0.0.1');
    assert.strictEqual(await resolve('nobody.local', 300, mdnsTarget()), undefined);
});

test('mDNS: the Keil driver\'s responders (lazy, no address record)', async () => {
    // The same fake as tools/keil/tests, with all of its answering styles
    const { spawn } = await import('child_process');
    const { python } = await import('./helpers');
    const script = 'import sys, time; sys.path.insert(0, sys.argv[1]); import fake_mdns; m = fake_mdns.FakeMdns(); print(m.port, flush=True); sys.stdin.read()';
    const child = spawn(python(), ['-c', script, path.join(ROOT, '..', 'keil', 'tests')], { stdio: ['pipe', 'pipe', 'inherit'] });
    try {
        const port = await new Promise<number>(res => child.stdout!.once('data', d => res(Number(String(d).trim()))));
        const found = await browse(GDB_SERVICE, 1500, undefined, { address: '127.0.0.1', port, allInterfaces: false });
        assert.deepStrictEqual(found.map(d => [d.instance, d.host, d.address, d.port]), [
            ['bench', 'bench-probe.local', '127.0.0.1', 3333],          // No A record: the responder's address
            ['GDB-AAAA01', 'gdb-aaaa01.local', '127.0.0.1', 3333],
            ['GDB-BBBB02', 'gdb-bbbb02.local', '10.1.2.3', 4444],       // SRV and A asked separately
        ]);
    } finally {
        child.stdin!.end();
        child.kill();
    }
});

test('HTTP: status, device errors, unreachable', async () => {
    const http = new DeviceHttp('127.0.0.1', device.ports.http);
    const status = await http.get('/api/status');
    assert.strictEqual(status.target.core, 'Cortex-M4');
    await assert.rejects(http.get('/api/nothing'), (e: unknown) => e instanceof HttpError && e.status === 404);
    await assert.rejects(new DeviceHttp('127.0.0.1', 1).get('/api/status', 1000), Unreachable);
});

test('HTTP: admin password', async () => {
    await device.set({ password: 'secret' });
    try {
        await assert.rejects(new DeviceHttp('127.0.0.1', device.ports.http).get('/api/status'), AuthRequired);
        await assert.rejects(new DeviceHttp('127.0.0.1', device.ports.http, 'wrong').get('/api/status'), AuthRequired);
        const status = await new DeviceHttp('127.0.0.1', device.ports.http, 'secret').get('/api/status');
        assert.strictEqual(status.hostname, 'gdb-test01');
        // The WebSocket too
        await assert.rejects(SimpleWebSocket.connect({
            address: '127.0.0.1', port: device.ports.http, path: '/api/events',
            headers: { Host: `127.0.0.1:${device.ports.http}`, Origin: `http://127.0.0.1:${device.ports.http}` },
        }), (e: unknown) => e instanceof HandshakeError && e.status === 401);
    } finally {
        await device.set({ password: '' });
    }
});

test('WebSocket: Origin must match Host; status events arrive', async () => {
    const host = `127.0.0.1:${device.ports.http}`;
    await assert.rejects(SimpleWebSocket.connect({ address: '127.0.0.1', port: device.ports.http, path: '/api/events', headers: { Host: host, Origin: 'http://evil' } }),
        (e: unknown) => e instanceof HandshakeError && e.status === 403);
    const ws = await SimpleWebSocket.connect({ address: '127.0.0.1', port: device.ports.http, path: '/api/events', headers: { Host: host, Origin: `http://${host}` } });
    const messages: string[] = [];
    ws.on('message', (m: string) => messages.push(m));
    let closed = false;
    ws.on('close', () => {
        closed = true;
    });
    ws.send('ping');
    await waitFor('the server to count the client', async () => (await device.state()).ws_clients === 1);
    await device.set({ target: { state: 'halted' } });
    await waitFor('a status event', () => messages.includes('{"type": "status"}'));
    ws.close();
    await waitFor('close', () => closed);
    await waitFor('the server to drop the client', async () => (await device.state()).ws_clients === 0);
});

test('RSP + flash: program, verify by CRC, reset, detach', async () => {
    const segments = parseIntelHex(fs.readFileSync(path.join(FIXTURES, 'expected', 'd2_O0.hex'), 'latin1'));
    const rsp = await RspClient.connect('127.0.0.1', device.ports.gdb);
    assert.strictEqual(rsp.watcher, false);
    assert.strictEqual(rsp.packetSize, 0x1000);
    const phases: string[] = [];
    try {
        const result = await programFlash(rsp, segments, { onProgress: p => phases.push(p.phase) });
        assert.strictEqual(result.bytes, segments.reduce((n, s) => n + s.data.length, 0));
        assert.ok(result.reset);
    } finally {
        await rsp.close();
    }
    assert.deepStrictEqual([...new Set(phases)], ['check', 'erase', 'write', 'verify', 'reset']);
    for (const s of segments) {
        assert.ok((await device.flash(s.addr, s.data.length)).equals(s.data), `flash at 0x${s.addr.toString(16)}`);
    }
    const packets: string[] = (await device.state()).gdb_packets;
    assert.ok(packets.some(p => p.startsWith('vFlashErase:8000000,')), 'erased from the start of the flash');
    assert.ok(packets.includes('vFlashDone'));
    assert.ok(packets.some(p => p.startsWith('qCRC:')));
    assert.ok(packets.includes('D'), 'detached');
});

test('flash: outside the flash, keep ranges, cancel', async () => {
    const rsp = await RspClient.connect('127.0.0.1', device.ports.gdb);
    try {
        await assert.rejects(programFlash(rsp, [{ addr: 0x0800ff00, data: Buffer.alloc(0x200) }]),
            (e: unknown) => e instanceof FlashError && e.code === 'outside-flash');
        await assert.rejects(programFlash(rsp, [{ addr: 0x08000000, data: Buffer.alloc(16) }], { keep: [[0x08000200, 0x08000300]] }),
            (e: unknown) => e instanceof FlashError && e.code === 'keep');
        let writes = 0;
        await assert.rejects(programFlash(rsp, [{ addr: 0x08000000, data: Buffer.alloc(0x4000, 0x5a) }], {
            onProgress: p => {
                if (p.phase === 'write') {
                    writes++;
                }
            },
            isCancelled: () => writes > 2,
        }), (e: unknown) => e instanceof FlashError && e.code === 'cancelled');
    } finally {
        await rsp.close();
    }
});

test('RSP: a second connection watches while another one controls', async () => {
    const control = await RspClient.connect('127.0.0.1', device.ports.gdb);
    try {
        const watch = await RspClient.connect('127.0.0.1', device.ports.gdb, { watch: true });
        try {
            assert.ok(watch.features.includes('gdbs-watch+'));
            const word = await watch.read(0x08000000, 4);
            assert.strictEqual(word.length, 4);
        } finally {
            await watch.close();
        }
    } finally {
        await control.close();
    }
});

test('RSP: addresses at 0x80000000 and up go out unsigned; an error answer is a RspReadError', async () => {
    await device.set({ gdb_log_clear: true });
    const rsp = await RspClient.connect('127.0.0.1', device.ports.gdb);
    try {
        await assert.rejects(rsp.read(0x90000000, 4), RspReadError);
        const packets: string[] = (await device.state()).gdb_packets;
        assert.ok(packets.includes('m90000000,4'), packets.join(' '));
    } finally {
        await rsp.close();
    }
});

test('RSP: a timeout ends the connection (a late answer must not pair with the next command)', async () => {
    const rsp = await RspClient.connect('127.0.0.1', device.ports.gdb);
    // The fake answers reads of 0xDEAD1000 after 0.6 s
    await assert.rejects(rsp.command('mdead1000,4', 100), /no answer/);
    await assert.rejects(rsp.command('m8000000,4'), RspClosed);
    rsp.destroy();
});

test('HTTP: a refused connection is marked as not sent (safe to retry), a slow answer is not', async () => {
    await assert.rejects(new DeviceHttp('127.0.0.1', 1).get('/api/status', 1000), (e: unknown) => e instanceof Unreachable && e.notSent);
    // A server that takes the request and never answers
    const net = await import('net');
    const server = net.createServer(() => undefined).listen(0, '127.0.0.1');
    await new Promise(resolve => server.once('listening', resolve));
    try {
        const port = (server.address() as import('net').AddressInfo).port;
        await assert.rejects(new DeviceHttp('127.0.0.1', port).post('/api/target/reset', {}, 300),
            (e: unknown) => e instanceof Unreachable && !e.notSent);
    } finally {
        server.close();
    }
});
