#!/usr/bin/env python3
"""Compare newly built dual-slot sensor OTA images (.img) against previous releases (issue #177).

Reports total size delta, changed 4 KB flash pages, and effective resumable-OTA transfer size
(bytes & 80-byte blocks) relative to each prior release (same product and same slot).

Examples:
    uv run tools/ota_diff_report.py --firmware build/fw/firmware --prev-dir /path/to/prev_imgs
    uv run tools/ota_diff_report.py --firmware in/firmware --github-repo HclX/openwyzesense \
        --last-releases 5 --append-notes dist/README.md --best-effort
"""

import argparse
import json
import math
import os
import pathlib
import re
import sys
import urllib.error
import urllib.request

PAGE_SIZE = 4096
OTA_BLOCK_SIZE = 80
SLOT_SIZE = 56 * 1024

SENSOR_PRODUCTS = [
    'sensor-contact-v1',
    'sensor-motion-v1',
    'sensor-leak-v2',
    'sensor-climate-v2',
]

# Matches either build output ("sensor-contact-v1-slot-a.img") or release asset
# ("ows-ota-sensor-contact-v1-slot-a-v0.2.23.img").
IMG_RE = re.compile(r'^(?:ows-ota-)?(sensor-[a-z0-9-]+)-(slot-[ab])(?:-[^/]+)?\.img$')


def compare_slot_images(old_bytes: bytes, new_bytes: bytes) -> dict:
    """Compute page-level resumable-OTA diff metrics between old_bytes and new_bytes."""
    total_pages = math.ceil(len(new_bytes) / PAGE_SIZE)
    changed_pages: list[int] = []
    changed_bytes = 0
    for p in range(total_pages):
        start = p * PAGE_SIZE
        new_page = new_bytes[start : start + PAGE_SIZE]
        old_page = old_bytes[start : start + PAGE_SIZE]
        if new_page != old_page:
            changed_pages.append(p)
            changed_bytes += len(new_page)
    skipped_pages = total_pages - len(changed_pages)
    blocks = math.ceil(changed_bytes / OTA_BLOCK_SIZE)
    return {
        'old_size': len(old_bytes),
        'new_size': len(new_bytes),
        'size_delta': len(new_bytes) - len(old_bytes),
        'total_pages': total_pages,
        'changed_pages': len(changed_pages),
        'skipped_pages': skipped_pages,
        'changed_page_indices': changed_pages,
        'changed_bytes': changed_bytes,
        'ota_blocks': blocks,
        'saved_pct': (100.0 * skipped_pages / total_pages) if total_pages else 0.0,
    }


def index_local_images(directory: pathlib.Path) -> dict[tuple[str, str], pathlib.Path]:
    """Map (product, slot) -> path for all dual-slot sensor .img files in directory."""
    found: dict[tuple[str, str], pathlib.Path] = {}
    if not directory.is_dir():
        return found
    for path in sorted(directory.glob('*.img')):
        m = IMG_RE.match(path.name)
        if m:
            found[(m.group(1), m.group(2))] = path
    return found


def _http_get(url: str, token: str | None = None, accept: str = 'application/vnd.github+json') -> bytes:
    headers = {'User-Agent': 'ows-ota-diff-report', 'Accept': accept}
    if token:
        headers['Authorization'] = f'Bearer {token}'
    req = urllib.request.Request(url, headers=headers)
    with urllib.request.urlopen(req, timeout=20) as resp:
        return resp.read()


def fetch_github_releases(
    repo: str,
    last_n: int,
    exclude_tag: str | None,
    token: str | None,
    slots: tuple[str, ...] = ('slot-a',),
) -> list[tuple[str, dict[tuple[str, str], bytes]]]:
    """Fetch previous releases' sensor OTA .img assets from GitHub Releases API."""
    url = f'https://api.github.com/repos/{repo}/releases?per_page={max(last_n + 5, 10)}'
    releases = json.loads(_http_get(url, token=token).decode('utf-8'))
    out: list[tuple[str, dict[tuple[str, str], bytes]]] = []
    for rel in releases:
        if rel.get('draft'):
            continue
        tag = rel.get('tag_name', '')
        if not tag or (exclude_tag and tag == exclude_tag):
            continue
        imgs: dict[tuple[str, str], bytes] = {}
        for asset in rel.get('assets', []):
            name = asset.get('name', '')
            m = IMG_RE.match(name)
            if not m:
                continue
            product, slot = m.group(1), m.group(2)
            if product not in SENSOR_PRODUCTS or slot not in slots:
                continue
            dl_url = asset.get('browser_download_url')
            if dl_url:
                imgs[(product, slot)] = _http_get(dl_url, token=token, accept='application/octet-stream')
        if imgs:
            out.append((tag, imgs))
            if len(out) >= last_n:
                break
    return out


def format_markdown(
    new_version: str,
    new_imgs: dict[tuple[str, str], bytes],
    comparisons: list[tuple[str, dict[tuple[str, str], bytes]]],
) -> str:
    """Format a Markdown report of image sizes and page-level OTA diffs against prior releases."""
    lines = [f'## OTA Size & Diff Report ({new_version})', '']
    lines.append('### Slot Image Sizes (56 KB slot limit = 57,344 B)')
    lines.append('')
    lines.append('| Target | Slot | Size | Headroom | Pages |')
    lines.append('|---|---|---:|---:|---:|')
    for product in SENSOR_PRODUCTS:
        for slot in ('slot-a', 'slot-b'):
            data = new_imgs.get((product, slot))
            if data is None:
                continue
            pages = math.ceil(len(data) / PAGE_SIZE)
            lines.append(f'| `{product}` | `{slot}` | {len(data):,} B | {SLOT_SIZE - len(data):,} B | {pages} |')
    lines.append('')

    if not comparisons:
        lines.append('_No previous releases with matching sensor `.img` assets found for diff comparison._')
        lines.append('')
        return '\n'.join(lines)

    lines.append('### Resumable OTA Diff vs. Previous Releases (same slot, 4 KB pages)')
    lines.append('')
    lines.append('| From Release | Target | Size Delta | Changed Pages | OTA Transfer | Skipped |')
    lines.append('|---|---|---:|---:|---:|---:|')
    for prev_tag, prev_imgs in comparisons:
        for product in SENSOR_PRODUCTS:
            for slot in ('slot-a', 'slot-b'):
                old_b = prev_imgs.get((product, slot))
                new_b = new_imgs.get((product, slot))
                if old_b is None or new_b is None:
                    continue
                d = compare_slot_images(old_b, new_b)
                sign = '+' if d['size_delta'] >= 0 else ''
                lines.append(
                    f'| `{prev_tag}` | `{product}` ({slot}) | {sign}{d["size_delta"]} B | '
                    f'{d["changed_pages"]}/{d["total_pages"]} | '
                    f'{d["changed_bytes"] / 1024:.1f} KB ({d["ota_blocks"]} blk) | '
                    f'{d["saved_pct"]:.0f}% |'
                )
    lines.append('')
    return '\n'.join(lines)


def main() -> int:
    ap = argparse.ArgumentParser(description='Report dual-slot OTA size and 4 KB page diffs against prior releases.')
    ap.add_argument('--firmware', type=pathlib.Path, required=True, help='Directory containing newly built *.img files')
    ap.add_argument('--version', default='current', help='Label for the new build/release')
    ap.add_argument('--prev-dir', type=pathlib.Path, help='Local directory of previous *.img files')
    ap.add_argument('--prev-label', default='previous', help='Label for --prev-dir')
    ap.add_argument('--github-repo', help='GitHub repo (owner/name) to fetch previous releases from')
    ap.add_argument('--last-releases', type=int, default=5, help='Number of previous GitHub releases to compare')
    ap.add_argument('--exclude-tag', help='Tag name to skip (e.g. current tag)')
    ap.add_argument('--append-notes', type=pathlib.Path, help='Append the Markdown report to this file')
    ap.add_argument('--best-effort', action='store_true', help='Do not fail on GitHub API/network errors')
    args = ap.parse_args()

    new_paths = index_local_images(args.firmware)
    new_imgs = {k: p.read_bytes() for k, p in new_paths.items()}
    if not new_imgs:
        print(f'No dual-slot sensor .img files found in {args.firmware}', file=sys.stderr)
        return 1

    comparisons: list[tuple[str, dict[tuple[str, str], bytes]]] = []
    if args.prev_dir:
        prev_paths = index_local_images(args.prev_dir)
        comparisons.append((args.prev_label, {k: p.read_bytes() for k, p in prev_paths.items()}))

    if args.github_repo:
        token = os.environ.get('GH_TOKEN') or os.environ.get('GITHUB_TOKEN')
        try:
            comparisons.extend(
                fetch_github_releases(
                    args.github_repo,
                    args.last_releases,
                    exclude_tag=args.exclude_tag,
                    token=token,
                )
            )
        except (urllib.error.URLError, OSError, json.JSONDecodeError) as e:
            msg = f'warning: failed to fetch prior releases from {args.github_repo}: {e}'
            if args.best_effort:
                print(msg, file=sys.stderr)
            else:
                print(msg, file=sys.stderr)
                return 1

    report = format_markdown(args.version, new_imgs, comparisons)
    print(report)

    if args.append_notes and args.append_notes.exists():
        with args.append_notes.open('a', encoding='utf-8') as f:
            f.write('\n' + report)

    summary = os.environ.get('GITHUB_STEP_SUMMARY')
    if summary:
        with open(summary, 'a', encoding='utf-8') as f:
            f.write('\n' + report)

    return 0


if __name__ == '__main__':
    raise SystemExit(main())
