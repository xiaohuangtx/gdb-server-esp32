// Builds dist/gdb-esp32.vsix: compiles, puts the repository's LICENSE next to
// package.json (vsce takes it from there), packages, removes the copy.
const { execSync } = require('child_process');
const fs = require('fs');
const path = require('path');

const root = path.join(__dirname, '..');
const license = path.join(root, 'LICENSE');
const run = command => execSync(command, { cwd: root, stdio: 'inherit' });

run('npx tsc -p ./');
fs.mkdirSync(path.join(root, 'dist'), { recursive: true });
fs.copyFileSync(path.join(root, '..', '..', 'LICENSE'), license);
try {
    run('npx vsce package --no-dependencies -o dist/gdb-esp32.vsix');
} finally {
    fs.rmSync(license, { force: true });
}
