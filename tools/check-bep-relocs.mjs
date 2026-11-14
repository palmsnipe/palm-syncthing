import { execFileSync } from 'node:child_process';

const [elf, readelf] = process.argv.slice(2);
const relocations = execFileSync(readelf, ['-rW', elf], { encoding: 'utf8' });
for (const type of relocations.matchAll(/\bR_68K_\w+/g)) {
  if (!/^R_68K_(?:NONE|PC8|PC16|PC32)$/.test(type[0])) {
    throw new Error(`BEP resource needs an absolute relocation: ${type[0]}`);
  }
}
