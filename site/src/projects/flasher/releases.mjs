export function firmwareRepository(downloadUrl) {
  return /^https:\/\/github\.com\/([\w.-]+\/[\w.-]+)\/releases\/latest\/download\//.exec(downloadUrl)?.[1];
}

export async function fetchFirmwareReleases(repository, signal) {
  const endpoint = `https://api.github.com/repos/${repository}/releases?per_page=100`;
  const releases = [];
  for (let page = 1; ; page++) {
    const response = await fetch(`${endpoint}&page=${page}`, { signal });
    if (!response.ok) throw Error(`GitHub Releases returned ${response.status}`);
    releases.push(...await response.json());
    if (!response.headers.get('link')?.includes('rel="next"')) return releases;
  }
}

export function boardReleases(releases, repository, filename, latestTag) {
  const downloadRoot = `https://github.com/${repository}/releases/download/`;
  return releases.flatMap(release => {
    if (!release.tag_name || release.draft || release.tag_name === latestTag) return [];
    const asset = release.assets.find(item => item.name === filename && item.state === 'uploaded' &&
      item.browser_download_url?.startsWith(downloadRoot) && item.browser_download_url.endsWith(`/${filename}`));
    return asset ? [{ tag: release.tag_name, label: release.name || release.tag_name, url: asset.browser_download_url }] : [];
  });
}
