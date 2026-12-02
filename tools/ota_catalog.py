#!/usr/bin/env python3
"""Builds ota-catalog.json from OpenWyzeSense + WyzeSense Relay releases and ota/rules.json.

CI runs this on release / rule updates / daily schedule and publishes ota-catalog.json to the
`ota-catalog` branch so wyzesense2mqtt-rs reads a single static URL with no GitHub API rate limit.
"""

import argparse
import datetime as dt
import json
import pathlib
import re
import urllib.request

FORMAT = 'openwyzesense-ota-catalog'
SCHEMA = 1
DEFAULT_REPOS = {
    'openwyzesense': 'HclX/openwyzesense',
    'wyzesenserelay': 'HclX/wyzesenserelay',
}
TAG_RE = re.compile(r'^v(\d+)\.(\d+)\.(\d+)(?:-(.+))?$')


def parse_version_u32(tag: str) -> int | None:
    m = TAG_RE.match(tag.strip())
    if not m:
        return None
    major, minor, patch = int(m.group(1)), int(m.group(2)), int(m.group(3))
    if major > 255 or minor > 255 or patch > 255:
        return None
    return (major << 24) | (minor << 16) | (patch << 8)


def _http_get_json(url: str, token: str | None = None):
    headers = {'Accept': 'application/vnd.github+json', 'User-Agent': 'openwyzesense-ota-catalog'}
    if token:
        headers['Authorization'] = f'Bearer {token}'
    req = urllib.request.Request(url, headers=headers)
    with urllib.request.urlopen(req, timeout=30) as resp:
        return json.loads(resp.read().decode('utf-8'))


def fetch_github_releases(repo: str, token: str | None = None, limit: int = 30) -> list[dict]:
    releases = _http_get_json(f'https://api.github.com/repos/{repo}/releases?per_page={limit}', token)
    entries = []
    for rel in releases:
        if rel.get('draft'):
            continue
        tag = rel.get('tag_name') or ''
        assets = {a['name']: a['browser_download_url'] for a in rel.get('assets', [])}
        manifest_url = assets.get('manifest.json')
        if not manifest_url:
            continue
        try:
            manifest = _http_get_json(manifest_url, token)
        except Exception:
            continue
        if manifest.get('format') != 'openwyzesense-release':
            continue
        body = (rel.get('body') or '').strip()
        summary = next((line.strip() for line in body.splitlines() if line.strip() and not line.startswith('#')), '')
        entries.append(
            {
                'version': manifest.get('version') or tag,
                'version_u32': parse_version_u32(manifest.get('version') or tag),
                'channel': 'prerelease' if rel.get('prerelease') or '-' in tag else 'stable',
                'published_at': rel.get('published_at') or '',
                'release_url': rel.get('html_url') or f'https://github.com/{repo}/releases/tag/{tag}',
                'summary': summary[:240],
                'base_url': f'https://github.com/{repo}/releases/download/{tag}',
                'manifest_url': manifest_url,
                'files': manifest.get('files', []),
            }
        )
    return entries


def load_local_release(path: pathlib.Path, base_url: str | None = None, channel: str | None = None) -> dict:
    manifest = json.loads((path / 'manifest.json').read_text(encoding='utf-8'))
    if manifest.get('format') != 'openwyzesense-release':
        raise ValueError(f'{path / "manifest.json"}: unexpected manifest format {manifest.get("format")!r}')
    version = manifest['version']
    resolved_base = base_url or str(path.resolve())
    return {
        'version': version,
        'version_u32': parse_version_u32(version),
        'channel': channel or ('prerelease' if '-' in version else 'stable'),
        'published_at': '',
        'release_url': '',
        'summary': '',
        'base_url': resolved_base,
        'manifest_url': f'{resolved_base.rstrip("/")}/manifest.json',
        'files': manifest.get('files', []),
    }


def load_rules(path: pathlib.Path | None) -> list[dict]:
    if not path or not path.is_file():
        return []
    doc = json.loads(path.read_text(encoding='utf-8'))
    rules = doc.get('rules', [])
    if not isinstance(rules, list):
        raise ValueError(f'{path}: rules must be a list')
    for rule in rules:
        if not rule.get('id') or not rule.get('product') or not rule.get('action'):
            raise ValueError(f'{path}: rule missing required fields (id, product, action): {rule!r}')
        if rule['action'] not in ('target', 'block', 'annotate'):
            raise ValueError(f'{path}: unsupported rule action {rule["action"]!r}')
    return rules


def build_catalog(
    releases_by_source: dict[str, list[dict]], rules: list[dict], generated_at: str | None = None
) -> dict:
    ts = generated_at or dt.datetime.now(dt.timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')
    ordered = {}
    for source, items in releases_by_source.items():
        ordered[source] = sorted(
            items,
            key=lambda r: (r.get('version_u32') or 0, r.get('published_at') or '', r.get('version') or ''),
            reverse=True,
        )
    return {
        'format': FORMAT,
        'schema': SCHEMA,
        'generated_at': ts,
        'releases': ordered,
        'rules': rules,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='Generate ota-catalog.json for wyzesense2mqtt-rs')
    ap.add_argument('--rules', type=pathlib.Path, default=pathlib.Path('ota/rules.json'))
    ap.add_argument('--out', type=pathlib.Path, required=True)
    ap.add_argument('--ows-repo', default=DEFAULT_REPOS['openwyzesense'])
    ap.add_argument('--relay-repo', default=DEFAULT_REPOS['wyzesenserelay'])
    ap.add_argument('--token', default=None, help='GitHub token (optional; defaults to GITHUB_TOKEN env)')
    ap.add_argument('--local-ows', type=pathlib.Path, action='append', default=[], help='Local OWS release dir')
    ap.add_argument('--local-relay', type=pathlib.Path, action='append', default=[], help='Local relay release dir')
    a = ap.parse_args(argv)

    import os

    token = a.token or os.environ.get('GITHUB_TOKEN')
    if a.local_ows or a.local_relay:
        releases = {
            'openwyzesense': [load_local_release(p) for p in a.local_ows],
            'wyzesenserelay': [load_local_release(p) for p in a.local_relay],
        }
    else:
        releases = {
            'openwyzesense': fetch_github_releases(a.ows_repo, token),
            'wyzesenserelay': fetch_github_releases(a.relay_repo, token),
        }

    catalog = build_catalog(releases, load_rules(a.rules))
    a.out.parent.mkdir(parents=True, exist_ok=True)
    a.out.write_text(json.dumps(catalog, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
