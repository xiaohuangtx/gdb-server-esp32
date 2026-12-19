import * as assert from 'assert';
import * as fs from 'fs';
import * as path from 'path';
import { test } from 'node:test';
import { ROOT } from './helpers';

// eslint-disable-next-line @typescript-eslint/no-var-requires
const { allStrings } = require(path.join(ROOT, 'scripts', 'l10n-strings.js'));

const json = (file: string) => JSON.parse(fs.readFileSync(path.join(ROOT, file), 'utf8'));

test('every UI string has a Chinese translation, and no translation is left over', () => {
    const strings: string[] = allStrings(ROOT);
    const bundle = json('l10n/bundle.l10n.zh-cn.json');
    assert.ok(strings.length > 100);
    assert.deepStrictEqual(strings.filter(s => !(s in bundle)), [], 'missing in l10n/bundle.l10n.zh-cn.json');
    assert.deepStrictEqual(Object.keys(bundle).filter(k => !strings.includes(k)), [], 'unused in l10n/bundle.l10n.zh-cn.json');
    for (const [key, value] of Object.entries<string>(bundle)) {
        const want = (key.match(/\{\d\}/g) ?? []).sort();
        assert.deepStrictEqual((value.match(/\{\d\}/g) ?? []).sort(), want, `placeholders of "${key}"`);
    }
});

test('package.json: every %key% is in both nls files, and nothing else', () => {
    const text = fs.readFileSync(path.join(ROOT, 'package.json'), 'utf8');
    const keys = [...new Set([...text.matchAll(/"%([\w.]+)%"/g)].map(m => m[1]))].sort();
    for (const file of ['package.nls.json', 'package.nls.zh-cn.json']) {
        assert.deepStrictEqual(Object.keys(json(file)).sort(), keys, file);
    }
});

test('package.json: commands used in menus, views and code are declared', () => {
    const pkg = json('package.json');
    const declared = new Set<string>(pkg.contributes.commands.map((c: any) => c.command));
    for (const [menu, items] of Object.entries<any[]>(pkg.contributes.menus)) {
        for (const item of items) {
            assert.ok(declared.has(item.command), `${menu}: ${item.command}`);
        }
    }
    const src = fs.readdirSync(path.join(ROOT, 'src')).filter(f => f.endsWith('.ts'))
        .map(f => fs.readFileSync(path.join(ROOT, 'src', f), 'utf8')).join('\n');
    const registered = [...src.matchAll(/register\('(gdbEsp32\.\w+)'/g)].map(m => m[1]);
    assert.deepStrictEqual([...declared].sort(), [...registered].sort(), 'declared == registered');
    for (const m of src.matchAll(/command: '(gdbEsp32\.\w+)'/g)) {
        assert.ok(declared.has(m[1]), m[1]);
    }
    // Settings read in the code exist (other than launch.json's and Cortex-Debug's)
    const foreign = new Set(['configurations', 'armToolchainPrefix', 'armToolchainPath', 'openocdPath', 'JLinkGDBServerPath']);
    const settings = new Set(Object.keys(pkg.contributes.configuration.properties));
    for (const m of src.matchAll(/(?:get|update)<[^>]+>\('([\w.]+)'/g)) {
        assert.ok(settings.has('gdbEsp32.' + m[1]) || foreign.has(m[1]), m[1]);
    }
});
