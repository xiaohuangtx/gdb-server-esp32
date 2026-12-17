// Lists the l10n strings of src/ (vscode.l10n.t via util's t), as JSON keys:
//   node scripts/l10n-strings.js            -> all strings
//   node scripts/l10n-strings.js --missing  -> those without a zh-cn translation
// test/unit/l10n.test.ts checks the same with the same parser.
const fs = require('fs');
const path = require('path');

function sources(dir) {
    const out = [];
    for (const name of fs.readdirSync(dir)) {
        const file = path.join(dir, name);
        if (fs.statSync(file).isDirectory()) {
            out.push(...sources(file));
        } else if (name.endsWith('.ts')) {
            out.push(file);
        }
    }
    return out;
}

/** The first argument of every t(...) call: a '...' string literal */
function strings(text) {
    const found = [];
    const pattern = /(?<![\w.])t\(\s*'((?:[^'\\]|\\.)*)'/g;
    for (let m = pattern.exec(text); m; m = pattern.exec(text)) {
        // The literal's value: JSON-like escapes
        found.push(m[1].replace(/\\'/g, '\'').replace(/\\"/g, '"').replace(/\\\\/g, '\\'));
    }
    return found;
}

function allStrings(root) {
    const set = new Set();
    for (const file of sources(path.join(root, 'src'))) {
        for (const s of strings(fs.readFileSync(file, 'utf8'))) {
            set.add(s);
        }
    }
    return [...set].sort();
}

module.exports = { allStrings };

if (require.main === module) {
    const root = path.join(__dirname, '..');
    const list = allStrings(root);
    if (process.argv.includes('--missing')) {
        const bundle = JSON.parse(fs.readFileSync(path.join(root, 'l10n', 'bundle.l10n.zh-cn.json'), 'utf8'));
        const missing = {};
        for (const s of list) {
            if (!(s in bundle)) {
                missing[s] = '';
            }
        }
        console.log(JSON.stringify(missing, null, 2));
    } else {
        console.log(JSON.stringify(list, null, 2));
    }
}
