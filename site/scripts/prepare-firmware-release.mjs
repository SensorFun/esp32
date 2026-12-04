import { constants, copyFileSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { checkBundle } from './check-bundle.mjs';

const [dist, repository, assets] = process.argv.slice(2);
if (!dist || !assets || !/^[\w.-]+\/[\w.-]+$/.test(repository ?? '')) {
  throw Error('Usage: node scripts/prepare-firmware-release.mjs <dist> <owner/repo> <assets-dir>');
}

const workspace = fileURLToPath(new URL('../..', import.meta.url));
const { bundled, problems } = checkBundle(dist, workspace, { allBoards: true });
if (problems.length || !bundled.length) {
  throw Error(['Cannot publish firmware from this bundle', ...problems].join('\n'));
}

const firmwareRoot = path.join(dist, 'firmware');
const manifestPath = path.join(firmwareRoot, 'index.json');
const manifest = JSON.parse(readFileSync(manifestPath, 'utf8'));
const downloads = `https://github.com/${repository}/releases/latest/download`;
mkdirSync(assets, { recursive: true });
for (const pair of bundled) {
  const [project, board] = pair.split('/');
  const filename = `${project}-${board}.bin`;
  copyFileSync(path.join(firmwareRoot, project, board, 'firmware.bin'), path.join(assets, filename), constants.COPYFILE_EXCL);
  manifest[project][board].download_url = `${downloads}/${filename}`;
}
writeFileSync(manifestPath, JSON.stringify(manifest));
