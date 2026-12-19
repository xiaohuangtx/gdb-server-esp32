import * as assert from 'assert';
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import { test } from 'node:test';
import { FaultReport, bestMatch, findingText, parseAddr2line, reportMarkdown } from '../../src/core/fault';
import { decimalLooking, eraseRanges, keepViolations, parseHex, parseNumber, parseRanges, unchangedSectors } from '../../src/core/flash';
import { elfLoadSegments, gdbLoadMisses, loadImage, parseIntelHex, preferHex } from '../../src/core/image';
import { buildQuery, parseResponse } from '../../src/core/mdns';
import { escapeBinary, gdbCrc32, parseFlashRegions } from '../../src/core/rsp';
import { editArrayElement, findTopLevelArray, setArrayElement } from '../../src/core/jsonc';
import { OutputFormatter, parseHexBytes, timestamp } from '../../src/core/stream';
import { findKeilSvd, keilPackRoots, listPackSvds, parseKeilSvd } from '../../src/core/svd';
import { parseDeviceRef } from '../../src/deviceRef';
import { ROOT, keilLikeElf } from './helpers';

const FIXTURES = path.join(ROOT, '..', 'skill', 'tests', 'fixtures');

// ---------------------------------------------------------------- images

test('ELF load segments match the toolchain\'s own hex (skill fixtures)', () => {
    for (const name of ['d2_O0', 'd4_O2', 'd5_O0', 'd5_O2']) {
        const elf = elfLoadSegments(fs.readFileSync(path.join(FIXTURES, `${name}.elf`)), name);
        const hex = parseIntelHex(fs.readFileSync(path.join(FIXTURES, 'expected', `${name}.hex`), 'latin1'));
        assert.deepStrictEqual(elf.map(s => [s.addr, s.data.toString('hex')]), hex.map(s => [s.addr, s.data.toString('hex')]), name);
    }
});

test('Intel HEX: extended addresses, later records win, merging, errors', () => {
    const rec = (addr: number, type: number, data: number[]) => {
        const b = [data.length, addr >> 8, addr & 0xff, type, ...data];
        const sum = (-b.reduce((a, x) => a + x, 0)) & 0xff;
        return ':' + Buffer.from([...b, sum]).toString('hex').toUpperCase();
    };
    const text = [
        rec(0, 4, [0x08, 0x00]),
        rec(0x0000, 0, [1, 2, 3, 4]),
        rec(0x0004, 0, [5, 6]),
        rec(0x0002, 0, [9]),           // Overwrites 3
        rec(0x0100, 0, [7]),
        rec(0, 1, []),
        rec(0x0200, 0, [8]),           // After EOF: ignored
    ].join('\r\n');
    const segs = parseIntelHex(text);
    assert.deepStrictEqual(segs.map(s => [s.addr, [...s.data]]), [[0x08000000, [1, 2, 9, 4, 5, 6]], [0x08000100, [7]]]);
    // Type 02 (segment): a record past the segment's end wraps to its start, as the specification says
    const wrapped = parseIntelHex([rec(0, 2, [0x10, 0x00]), rec(0xfffe, 0, [1, 2, 3, 4]), rec(0, 1, [])].join('\n'));
    assert.deepStrictEqual(wrapped.map(s => [s.addr, [...s.data]]), [[0x10000, [3, 4]], [0x1fffe, [1, 2]]]);
    assert.throws(() => parseIntelHex(':0100000001FF'), /checksum/);
    assert.throws(() => parseIntelHex('hello'), /not an Intel HEX/);
});

test('ELF checks: wrong machine, object files, not ELF', () => {
    const elf = fs.readFileSync(path.join(FIXTURES, 'd2_O0.elf'));
    const riscv = Buffer.from(elf);
    riscv.writeUInt16LE(243, 18);
    assert.throws(() => elfLoadSegments(riscv, 'x'), /RISC-V/);
    const object = Buffer.from(elf);
    object.writeUInt16LE(1, 16);
    assert.throws(() => elfLoadSegments(object, 'x'), /object file/);
    assert.throws(() => elfLoadSegments(Buffer.from('hello world, this is not an ELF file at all'), 'x'), /not an ELF/);
});

test('loadImage: .bin needs an address; preferHex picks the hex built with the ELF', () => {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'gdbesp32-'));
    try {
        const bin = path.join(dir, 'app.bin');
        fs.writeFileSync(bin, Buffer.from([1, 2, 3]));
        assert.throws(() => loadImage(bin), /no address/);
        assert.deepStrictEqual(loadImage(bin, 0x08004000).map(s => [s.addr, [...s.data]]), [[0x08004000, [1, 2, 3]]]);

        const elf = path.join(dir, 'app.elf');
        const hex = path.join(dir, 'app.hex');
        fs.copyFileSync(path.join(FIXTURES, 'd2_O0.elf'), elf);
        assert.strictEqual(preferHex(elf), elf, 'no hex: the ELF');
        fs.copyFileSync(path.join(FIXTURES, 'expected', 'd2_O0.hex'), hex);
        const now = Date.now() / 1000;
        fs.utimesSync(elf, now, now);
        fs.utimesSync(hex, now, now);
        assert.strictEqual(preferHex(elf), hex, 'hex of the same build');
        fs.utimesSync(hex, now - 60, now - 60);
        assert.strictEqual(preferHex(elf), elf, 'older hex: another build');
        assert.strictEqual(preferHex(hex), hex);
    } finally {
        fs.rmSync(dir, { recursive: true, force: true });
    }
});

// ---------------------------------------------------------------- flash planning

test('erase ranges: sectors per region, merged; outside the flash; keep ranges', () => {
    const regions = [
        { start: 0x08000000, length: 0x10000, blockSize: 0x4000 },
        { start: 0x08010000, length: 0x10000, blockSize: 0x10000 },
    ];
    const seg = (addr: number, size: number) => ({ addr, data: Buffer.alloc(size) });
    assert.deepStrictEqual(eraseRanges([seg(0x08000100, 0x100), seg(0x08003000, 0x2000)], regions), [[0x08000000, 0x08008000]]);
    assert.deepStrictEqual(eraseRanges([seg(0x0800f000, 0x2000)], regions), [[0x0800c000, 0x08020000]]);
    assert.throws(() => eraseRanges([seg(0x0801f000, 0x2000)], regions), /outside the flash/);
    assert.throws(() => eraseRanges([seg(0x08000000, 4)], []), /no flash driver/);
    // A kept range in the same sector as the image, not overlapping its bytes
    const bad = keepViolations([seg(0x08000000, 0x100)], regions, [[0x08003c00, 0x08004000]]);
    assert.strictEqual(bad.length, 1);
    assert.strictEqual(keepViolations([seg(0x08000000, 0x100)], regions, [[0x08004000, 0x08008000]]).length, 0);
});

test('parseRanges / parseNumber', () => {
    assert.deepStrictEqual(parseRanges(['0x0800F800-0x08010000', ' 100 - 200 ']), [[0x0800f800, 0x08010000], [0x100, 0x200]]);
    // Without 0x still hex (as the setting's pattern): decimal would protect nothing
    assert.deepStrictEqual(parseRanges(['08004000-08008000', '0800C000-08010000']), [[0x08004000, 0x08008000], [0x0800c000, 0x08010000]]);
    assert.throws(() => parseRanges(['0x200-0x100']));
    assert.throws(() => parseRanges(['abc']));
    // Settings' addresses and sizes (gdbEsp32.rtt.searchRange): hex with or without 0x
    assert.strictEqual(parseHex('20000000'), 0x20000000);
    assert.strictEqual(parseHex('0x10000'), 0x10000);
    assert.throws(() => parseHex('12g'));
    assert.strictEqual(parseNumber('0x10'), 16);
    assert.strictEqual(parseNumber('10'), 10);
    assert.strictEqual(parseNumber('1f'), 31);
});

test('unchanged sectors from the debugger log: only after the last load', () => {
    const log = 'I (1) gdb: Flash done: 100 bytes\nI (2) gdb: 3 of 4 sectors unchanged, left alone\nI (9) gdb: Flash done: 200 bytes\n';
    assert.strictEqual(unchangedSectors(log), undefined);
    assert.deepStrictEqual(unchangedSectors(log + 'I (10) gdb: 1 of 2 sectors unchanged, left alone\n'), { unchanged: 1, sectors: 2 });
});

test('GDB qCRC CRC-32, binary escaping, memory map', () => {
    assert.strictEqual(gdbCrc32(Buffer.from('123456789')), 0x0376e6e7);  // CRC-32/MPEG-2
    assert.deepStrictEqual([...escapeBinary(Buffer.from([0x23, 0x24, 0x7d, 0x2a, 0x41]))], [0x7d, 0x03, 0x7d, 0x04, 0x7d, 0x5d, 0x7d, 0x0a, 0x41]);
    const xml = '<memory-map><memory type="flash" start="0x8000000" length="0x10000"><property name="blocksize">0x400</property></memory>' +
        '<memory type="ram" start="0x20000000" length="0x10000"/></memory-map>';
    assert.deepStrictEqual(parseFlashRegions(xml), [{ start: 0x8000000, length: 0x10000, blockSize: 0x400 }]);
});

// ---------------------------------------------------------------- terminal output

test('terminal output: LF to CR LF, CR LF kept, lone CR kept', () => {
    const f = new OutputFormatter({ rtt: false, timestamps: false, hex: false });
    assert.strictEqual(f.push(Buffer.from('a\nb\r\nc\rd')), 'a\r\nb\r\nc\rd');
    assert.strictEqual(f.push(Buffer.from('\r')), '\r');
    assert.strictEqual(f.push(Buffer.from('\n')), '\n', 'CR LF split across chunks');
});

test('terminal output: UTF-8 split across chunks', () => {
    const f = new OutputFormatter({ rtt: false, timestamps: false, hex: false });
    const bytes = Buffer.from('温度 25\n', 'utf8');
    assert.strictEqual(f.push(bytes.subarray(0, 2)) + f.push(bytes.subarray(2)), '温度 25\r\n');
});

test('terminal output: RTT virtual terminals marked, switch split across chunks', () => {
    const f = new OutputFormatter({ rtt: true, timestamps: false, hex: false });
    const out = f.push(Buffer.from('boot\r\n\xff1err\r\n\xff', 'latin1')) + f.push(Buffer.from('0ok\n', 'latin1'));
    assert.strictEqual(out.replace(/\x1b\[\d+m/g, ''), 'boot\r\n1> err\r\nok\r\n');
    // A switch in the middle of a line ends it
    const g = new OutputFormatter({ rtt: true, timestamps: false, hex: false });
    assert.strictEqual(g.push(Buffer.from('ab\xff2cd', 'latin1')).replace(/\x1b\[\d+m/g, ''), 'ab\r\n2> cd');    // A character left unfinished at a switch stays with its terminal; the next one starts clean
    const u = new OutputFormatter({ rtt: true, timestamps: false, hex: false });
    const cut = Buffer.concat([Buffer.from('温', 'utf8').subarray(0, 2), Buffer.from('\xff1ok', 'latin1')]);
    assert.strictEqual(u.push(cut).replace(/\x1b\[\d+m/g, ''), '\ufffd\r\n1> ok');
});

test('terminal output: timestamps at line starts; hex dump with packet gaps', () => {
    let now = new Date(2026, 0, 1, 12, 34, 56, 789).getTime();
    const f = new OutputFormatter({ rtt: false, timestamps: true, hex: false, now: () => now });
    assert.strictEqual(f.push(Buffer.from('a\nb')).replace(/\x1b\[\d+m/g, ''), '[12:34:56.789] a\r\n[12:34:56.789] b');
    // Progress output (a lone CR): the timestamp written again over the old one, not overwritten by the text
    const p = new OutputFormatter({ rtt: false, timestamps: true, hex: false, now: () => now });
    assert.strictEqual(p.push(Buffer.from('10%\r20%\r')).replace(/\x1b\[\d+m/g, ''), '[12:34:56.789] 10%\r[12:34:56.789] 20%\r');
    assert.strictEqual(timestamp(now), '12:34:56.789');
    const h = new OutputFormatter({ rtt: false, timestamps: false, hex: true, now: () => now, gapMs: 100 });
    assert.strictEqual(h.push(Buffer.from([1, 2])), '01 02 ');
    now += 50;
    assert.strictEqual(h.push(Buffer.from([3])), '03 ');
    now += 200;
    assert.strictEqual(h.push(Buffer.from([0xff])), '\r\nFF ');
    assert.strictEqual(h.push(Buffer.alloc(16, 0xaa)).split('\r\n').length, 2, 'wraps at 16 bytes');
});

test('hex input like the device parses it', () => {
    assert.deepStrictEqual([...parseHexBytes('05 10, ff:1-2')], [5, 0x10, 0xff, 1, 2]);
    assert.deepStrictEqual([...parseHexBytes('510')], [5, 0x10]);
    assert.deepStrictEqual([...parseHexBytes('0xAB')], [0xab]);
    assert.throws(() => parseHexBytes('zz'));
});

// ---------------------------------------------------------------- faults

const ALL_CODES = ['lockup', 'iaccviol', 'daccviol', 'munstkerr', 'mstkerr', 'mlsperr', 'ibuserr', 'preciserr', 'impreciserr',
    'unstkerr', 'stkerr', 'lsperr', 'undefinstr', 'invstate', 'invpc', 'nocp', 'stkof', 'unaligned', 'divbyzero', 'vecttbl',
    'forced', 'debugevt', 'null_call', 'thumb_clear', 'pc_xn', 'pc_no_memory', 'wrong_arch', 'udf', 'unaligned_access',
    'no_memory_access', 'peripheral_access', 'read_only_write', 'frame_unreadable', 'frame_not_found', 'not_at_entry',
    'bad_initial_sp', 'bad_vector', 'bad_vector_table', 'no_fault', 'stale_flags'];

test('fault findings: a text for every code the firmware has (docs/http-api.md)', () => {
    const doc = fs.readFileSync(path.join(ROOT, '..', '..', 'docs', 'http-api.md'), 'utf8');
    const line = doc.split('\n').find(l => l.includes('`lockup` `iaccviol`'))!;
    const codes = [...line.matchAll(/`([a-z_]+)`/g)].map(m => m[1]);
    assert.deepStrictEqual(codes, ALL_CODES);
    for (const code of codes) {
        for (const lang of ['zh', 'en'] as const) {
            const text = findingText({ code, address: 0x20000000, extra: 4 }, lang);
            assert.notStrictEqual(text, code, `${code} (${lang})`);
            assert.ok(!text.includes('undefined'), `${code} (${lang}): ${text}`);
        }
    }
    assert.strictEqual(findingText({ code: 'preciserr', address: 0x30000000 }, 'zh'), '数据访问总线错误，地址 0x30000000');
    assert.strictEqual(findingText({ code: 'new_code' }, 'en'), 'new_code');
});

test('fault report as Markdown, addr2line output', () => {
    const report: FaultReport = {
        fault: true, exception: 3, lockup: false, source: 'gdb', age: 2,
        frame: { r0: 0, r1: 1, r2: 2, r3: 3, r12: 12, lr: 0x08000201, pc: 0x08000300, xpsr: 0x61000000, sp: 0x20001000, psp: false, exception: 0 },
        status: { cfsr: 0x8200, hfsr: 0x40000000, mmfar: 0, bfar: 0x30000000 },
        findings: [{ code: 'forced' }, { code: 'preciserr', address: 0x30000000 }],
    };
    const md = reportMarkdown(report, {
        lang: 'en', device: 'gdb-test01.local',
        pc: { file: '/src/main.c', line: 42, func: 'crash', uri: 'file:///src/main.c#L42' },
    });
    assert.match(md, /^# HardFault/);
    assert.match(md, /Precise data bus error at 0x30000000/);
    assert.match(md, /\[main\.c:42\]\(file:\/\/\/src\/main\.c#L42\)/);
    assert.match(md, /\| CFSR \| 0x00008200 \|/);

    const parsed = parseAddr2line('crash\r\n/src/main.c:42\n??\n??:0\nfoo\nC:\\src\\a.c:7 (discriminator 1)\n');
    assert.deepStrictEqual(parsed, [
        { func: 'crash', file: '/src/main.c', line: 42 },
        undefined,
        { func: 'foo', file: 'C:\\src\\a.c', line: 7 },
    ]);
});

// ---------------------------------------------------------------- mDNS packets, addresses

test('mDNS query and response parsing, with compression', () => {
    const q = buildQuery('_gdbserver._tcp.local', 12);
    assert.strictEqual(q.readUInt16BE(4), 1);
    assert.strictEqual(q.readUInt16BE(q.length - 2), 0x8001, 'unicast reply wanted');
    assert.deepStrictEqual(parseResponse(q), [], 'a query is not a response');
    assert.deepStrictEqual(parseResponse(Buffer.from([0, 0, 0x84, 0, 0, 0, 0, 1])), [], 'truncated');
});

test('device addresses as typed', () => {
    assert.deepStrictEqual(parseDeviceRef('gdb-a1b2c3.local'), { host: 'gdb-a1b2c3.local', port: undefined });
    assert.deepStrictEqual(parseDeviceRef(' 192.168.1.50:4444 '), { host: '192.168.1.50', port: 4444 });
    assert.deepStrictEqual(parseDeviceRef('[fe80::1]:3333'), { host: 'fe80::1', port: 3333 });
    assert.deepStrictEqual(parseDeviceRef('fe80::1'), { host: 'fe80::1' });
    assert.deepStrictEqual(parseDeviceRef('http://gdb-x.local/'), { host: 'gdb-x.local', port: undefined });
    assert.strictEqual(parseDeviceRef('a b'), undefined);
    assert.strictEqual(parseDeviceRef('host:99999'), undefined);
    assert.strictEqual(parseDeviceRef(''), undefined);
});

// ---------------------------------------------------------------- SVD files

test('SVD: the one a Keil project names, found in the installed packs', () => {
    const uvprojx = `<Targets><Target><TargetOption><TargetCommonOption>
          <Device>STM32F072CBTx</Device>
          <Vendor>STMicroelectronics</Vendor>
          <PackID>Keil.STM32F0xx_DFP.2.1.0</PackID>
          <SFDFile>$$Device:STM32F072CBTx$CMSIS\\SVD\\STM32F0x2.svd</SFDFile>
        </TargetCommonOption></TargetOption></Target></Targets>`;
    const svd = parseKeilSvd(uvprojx)!;
    assert.deepStrictEqual(svd, { device: 'STM32F072CBTx', vendor: 'Keil', pack: 'STM32F0xx_DFP', version: '2.1.0', file: 'CMSIS/SVD/STM32F0x2.svd' });
    assert.strictEqual(parseKeilSvd('<SFDFile></SFDFile><PackID>Keil.X.1.0.0</PackID>'), undefined);
    // Chosen by hand: a path of the project's (relative to the .uvprojx), no pack
    const own = parseKeilSvd('<Device>STM32F103C8</Device><SFDFile>..\\svd\\STM32F103xx.svd</SFDFile>')!;
    assert.deepStrictEqual(own, { device: 'STM32F103C8', file: '../svd/STM32F103xx.svd' });
    assert.deepStrictEqual(keilPackRoots('darwin'), [], 'Keil\'s own folder: Windows only');

    const root = fs.mkdtempSync(path.join(os.tmpdir(), 'packs-'));
    try {
        const put = (rel: string) => {
            const file = path.join(root, ...rel.split('/'));
            fs.mkdirSync(path.dirname(file), { recursive: true });
            fs.writeFileSync(file, '<device/>');
            return file;
        };
        assert.strictEqual(findKeilSvd(svd, [root]), undefined);
        // Another version only: the newest installed
        put('Keil/STM32F0xx_DFP/2.0.0/CMSIS/SVD/STM32F0x2.svd');
        const newer = put('Keil/STM32F0xx_DFP/2.0.10/CMSIS/SVD/STM32F0x2.svd');
        assert.strictEqual(findKeilSvd(svd, [root]), newer);
        // The project's version when there
        const exact = put('Keil/STM32F0xx_DFP/2.1.0/CMSIS/SVD/STM32F0x2.svd');
        assert.strictEqual(findKeilSvd(svd, [root]), exact);

        const ownFile = put('svd/STM32F103xx.svd');
        assert.strictEqual(findKeilSvd(own, [], path.join(root, 'MDK-ARM')), ownFile);
        assert.strictEqual(findKeilSvd(own, []), undefined, 'relative: needs the project\'s folder');
        assert.strictEqual(findKeilSvd({ file: ownFile }, []), ownFile, 'absolute');
        fs.rmSync(path.join(root, 'svd'), { recursive: true });
        put('Keil/STM32F0xx_DFP/.Web/ignored.svd');
        put('.Download/ignored.svd');
        const listed = listPackSvds([root]).map(p => `${p.pack} ${path.basename(p.file)}`).sort();
        assert.deepStrictEqual(listed, ['Keil/STM32F0xx_DFP/2.0.0 STM32F0x2.svd', 'Keil/STM32F0xx_DFP/2.0.10 STM32F0x2.svd',
            'Keil/STM32F0xx_DFP/2.1.0 STM32F0x2.svd']);
    } finally {
        fs.rmSync(root, { recursive: true, force: true });
    }
});

test('GDB would load a Keil .axf wrongly (RW data at its RAM address); the plugin\'s load image is right', () => {
    const { elf, code, rw } = keilLikeElf();
    assert.strictEqual(gdbLoadMisses(elf), true);
    assert.deepStrictEqual(elfLoadSegments(elf), [{ addr: 0x08000000, data: Buffer.concat([code, rw]) }], 'initial values in the flash after the code');
    for (const name of ['d2_O0.elf', 'd4_O2.elf', 'd5_O0.elf', 'd5_O2.elf']) {
        assert.strictEqual(gdbLoadMisses(fs.readFileSync(path.join(ROOT, '..', 'skill', 'tests', 'fixtures', name))), false, name);
    }
    assert.strictEqual(gdbLoadMisses(Buffer.from('not an elf')), false);
});

test('launch.json: one configuration changed or added in place, comments and layout kept', () => {
    const text = [
        '{',
        '\t// Top comment',
        '\t"version": "0.2.0",',
        '\t"configurations": [',
        '\t\t// old probe config',
        '\t\t{ "name": "a", "url": "http://x/*not a comment*/", "n": [1, 2] }, /* inline */',
        '\t\t// { "name": "disabled" },',
        '\t\t{',
        '\t\t\t"name": "b",',
        '\t\t\t"type": "gdb-esp32"',
        '\t\t},',
        '\t]',
        '}',
    ].join('\n');
    const span = findTopLevelArray(text, 'configurations')!;
    assert.deepStrictEqual(span.elements.map(e => JSON.parse(text.slice(e.start, e.end)).name), ['a', 'b']);
    const apply = (change: { start: number; end: number; text: string }) => text.slice(0, change.start) + change.text + text.slice(change.end);
    const replaced = apply(setArrayElement(text, span, 1, { name: 'b', executable: 'x.elf' }));
    assert.ok(replaced.includes('\t\t{\n\t\t\t"name": "b",\n\t\t\t"executable": "x.elf"\n\t\t},'), replaced);
    for (const kept of ['// Top comment', '// old probe config', '/* inline */', '// { "name": "disabled" },', '"url": "http://x/*not a comment*/"']) {
        assert.ok(replaced.includes(kept), kept);
    }
    const added = apply(setArrayElement(text, span, 2, { name: 'c' }));
    assert.ok(added.includes('\t\t},\n\t\t{\n\t\t\t"name": "c"\n\t\t},\n\t]'), added);
    const empty = '{\n    "configurations": []\n}';
    const emptySpan = findTopLevelArray(empty, 'configurations')!;
    const change = setArrayElement(empty, emptySpan, 0, { name: 'c' });
    assert.strictEqual(empty.slice(0, change.start) + change.text + empty.slice(change.end), '{\n    "configurations": [\n        {\n            "name": "c"\n        }\n    ]\n}');
    assert.strictEqual(findTopLevelArray('{ "other": { "configurations": [] } }', 'configurations'), undefined, 'top level only');
});

test('JSONC: a configuration changed property by property, comments inside it kept', () => {
    const text = [
        '{',
        '    "configurations": [',
        '        {',
        '            // Our board',
        '            "type": "gdb-esp32",',
        '            "name": "b", /* the name */',
        '            "executable": "${workspaceFolder}/old.axf", // built by Keil',
        '            "loadFile": "old.hex",',
        '            "svdFile": "x.svd" // registers',
        '        }',
        '    ]',
        '}',
    ].join('\n');
    const old = { type: 'gdb-esp32', name: 'b', executable: '${workspaceFolder}/old.axf', loadFile: 'old.hex', svdFile: 'x.svd' };
    const span = findTopLevelArray(text, 'configurations')!;
    const apply = (change: { start: number; end: number; text: string }, from = text) => from.slice(0, change.start) + change.text + from.slice(change.end);
    // A value changed, one gone (the last), one added
    const changed = apply(editArrayElement(text, span, 0, old,
        { type: 'gdb-esp32', name: 'b', executable: '${workspaceFolder}/new.axf', loadFile: 'old.hex', runToEntryPoint: 'main' }));
    assert.strictEqual(changed, [
        '{',
        '    "configurations": [',
        '        {',
        '            // Our board',
        '            "type": "gdb-esp32",',
        '            "name": "b", /* the name */',
        '            "executable": "${workspaceFolder}/new.axf", // built by Keil',
        '            "loadFile": "old.hex",',
        '            "runToEntryPoint": "main"',
        '        }',
        '    ]',
        '}',
    ].join('\n'));
    // One gone from the middle: its whole line; one added after a comment ending the last line
    const middle = apply(editArrayElement(text, span, 0, old, { type: 'gdb-esp32', name: 'b', executable: '${workspaceFolder}/old.axf', svdFile: 'x.svd', device: 'gdb-1.local' }));
    assert.ok(middle.includes('"executable": "${workspaceFolder}/old.axf", // built by Keil\n            "svdFile": "x.svd", // registers\n            "device": "gdb-1.local"\n        }'), middle);
    assert.ok(!middle.includes('loadFile'));
    // Nothing changed: nothing written
    const none = editArrayElement(text, span, 0, old, old);
    assert.strictEqual(none.text, '');
    assert.strictEqual(none.start, none.end);
    // Not an object to edit: replaced whole
    const arr = '{ "configurations": [ "x" ] }';
    assert.strictEqual(apply(editArrayElement(arr, findTopLevelArray(arr, 'configurations')!, 0, 'x', { name: 'y' }), arr).replace(/\s+/g, ''), '{"configurations":[{"name":"y"}]}');
});

test('Settings read as hex: numbers that look written as decimal are pointed out', () => {
    assert.deepStrictEqual(decimalLooking('0x20000000 65536'), [['65536', '0x10000']]);
    assert.deepStrictEqual(decimalLooking('20000000 10000'), [['10000', '0x2710']], 'an address (8 digits) is meant as hex');
    assert.deepStrictEqual(decimalLooking('0x08000000-0x08004000 08004000-08008000 FF00 0 9'), []);
});

test('Fault: of several files of a name, the one whose path ends like addr2line\'s, then the nearest to the ELF', () => {
    const files = ['/w/a/Core/Src/main.c', '/w/b/Core/Src/main.c', '/w/b/test/main.c'];
    assert.strictEqual(bestMatch(files, ['..', 'Core', 'Src', 'main.c'], '/w/b/MDK-ARM/Objects'), '/w/b/Core/Src/main.c');
    assert.strictEqual(bestMatch(files, ['..', 'Core', 'Src', 'main.c'], '/w/a/build'), '/w/a/Core/Src/main.c');
    assert.strictEqual(bestMatch(files, ['C:', 'x', 'test', 'MAIN.C'], '/w/a/build'), '/w/b/test/main.c', 'Windows paths, case aside');
    assert.strictEqual(bestMatch([], ['main.c'], '/w'), undefined);
});
