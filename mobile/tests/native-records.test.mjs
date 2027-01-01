import test from 'node:test';
import assert from 'node:assert/strict';
import { readdir, readFile } from 'node:fs/promises';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';

const modules = fileURLToPath(new URL('../modules', import.meta.url));

// Without @OptimizedRecord, Expo fills these classes through reflection. R8 removes what that needs,
// so the call works in a debug app and fails with a NullPointerException in the Play Store app.
test('every options class of the native modules survives release optimization', async () => {
  const files = (await readdir(modules, { recursive: true })).filter((name) => /[\\/]src[\\/]main[\\/].*\.kt$/u.test(name));
  let records = 0;
  for (const name of files) {
    const source = await readFile(join(modules, name), 'utf8');
    for (const match of source.matchAll(/^(.*)\r?\n.*\bclass (\w+)[^\n{]*:\s*Record\b/gmu)) {
      records += 1;
      assert.match(match[1], /^@OptimizedRecord$/u, `${match[2]} in ${name} needs @OptimizedRecord`);
    }
  }
  assert.ok(records >= 4, 'The options classes were not found.');
});
