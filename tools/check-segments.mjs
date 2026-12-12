import { readFileSync } from 'node:fs';
import { dirname, join } from 'node:path';

const [file] = process.argv.slice(2);
if (!file || process.argv.length !== 3) {
  console.error('usage: node tools/check-segments.mjs FILE.prc');
  process.exit(2);
}

const prc = readFileSync(file);
if (prc.length < 78 || !(prc.readUInt16BE(32) & 1)) throw new Error('Invalid PRC header');
const tableEnd = 78 + prc.readUInt16BE(76) * 10;
if (tableEnd > prc.length) throw new Error('Truncated PRC resource table');

// Resource sizes are implicit. Each payload ends at the next resource or EOF.
const resources = new Map();
let end = prc.length;
for (let at = tableEnd - 10; at >= 78; at -= 10) {
  const key = `${prc.toString('latin1', at, at + 4)}:${prc.readUInt16BE(at + 4)}`;
  const start = prc.readUInt32BE(at + 6);
  if (start < tableEnd || start >= end) throw new Error(`Invalid resource offset for ${key}`);
  if (resources.has(key)) throw new Error(`Duplicate resource ${key}`);
  resources.set(key, prc.subarray(start, end));
  end = start;
}

for (const [key, binary, limit] of [
  ['code:1', 'code0001.bin', 65000],
  ['ps68:1', 'bep-segment.bin', 32767],
  ['ps68:2', 'storage-segment.bin', 32767],
  ['psha:2', 'sha256-armlet.bin', 65000],
]) {
  const bytes = resources.get(key);
  if (!bytes) throw new Error(`Missing resource ${key}`);
  if (bytes.length > limit) throw new Error(`${key} exceeds ${limit} bytes (${bytes.length})`);
  if (!bytes.equals(readFileSync(join(dirname(file), binary))))
    throw new Error(`${key} differs from ${binary}`);
  console.log(`${key} uses ${bytes.length} bytes with ${limit - bytes.length} bytes of headroom`);
}
