import { execFileSync } from 'node:child_process';
import { constants, copyFileSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { checkBundle } from './check-bundle.mjs';
import { readCatalog, readFirmwareCatalog } from './boards-plugin.mjs';

const [dist, repository, tag, assets] = process.argv.slice(2);
if (!dist || !assets || !/^[\w.-]+\/[\w.-]+$/.test(repository ?? '') || !/^[A-Za-z0-9][\w.-]*$/.test(tag ?? '')) {
  throw Error('Usage: node scripts/prepare-firmware-release.mjs <dist> <owner/repo> <tag> <assets-dir>');
}

const workspace = fileURLToPath(new URL('../..', import.meta.url));
const { bundled, problems } = checkBundle(dist, workspace, { allBoards: true });
if (problems.length || !bundled.length) {
  throw Error(['Cannot publish firmware from this bundle', ...problems].join('\n'));
}

const firmwareRoot = path.join(dist, 'firmware');
const manifestPath = path.join(firmwareRoot, 'index.json');
const manifest = JSON.parse(readFileSync(manifestPath, 'utf8'));
const releases = `https://github.com/${repository}/releases`;
const versionDownloads = `${releases}/download/${encodeURIComponent(tag)}`;
const boards = readCatalog(workspace);
const boardNames = new Map(boards.map(({ id, name }) => [id, name]));
const notes = [];
for (const { id, name } of readFirmwareCatalog(workspace, boards)) {
  const entries = Object.entries(manifest[id] ?? {});
  if (!entries.length) continue;
  const folder = /^[A-Za-z0-9][\w-]*$/.test(name) ? name : id;
  const archive = `${folder}.zip`;
  mkdirSync(path.join(assets, folder), { recursive: true });
  notes.push(`## ${name}`, '', `- [All board files (${archive})](${versionDownloads}/${archive})`);
  for (const [board, info] of entries) {
    const filename = `${id}-${board}.bin`;
    copyFileSync(path.join(firmwareRoot, id, board, 'firmware.bin'), path.join(assets, folder, filename), constants.COPYFILE_EXCL);
    info.download_url = `${releases}/latest/download/${filename}`;
    info.release_tag = tag;
    notes.push(`- [${boardNames.get(board)}](${versionDownloads}/${filename}) (\`${board}\`)`);
  }
  execFileSync('zip', ['-qr', archive, folder], { cwd: assets });
  notes.push('');
}
writeFileSync(manifestPath, JSON.stringify(manifest));
writeFileSync(path.join(assets, 'release-notes.md'), notes.join('\n'));
