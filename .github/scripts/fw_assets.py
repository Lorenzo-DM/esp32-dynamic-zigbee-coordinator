#!/usr/bin/env python3
"""Shared firmware asset helpers for the release and GitHub Pages workflows.

Subcommands (run from the repository root, after `build_target.sh` filled `dist/`):

  release  -> prepare `release-assets/` (binaries, manifests, SHA256SUMS.txt)
  pages    -> assemble `_site/` (web flasher, firmware, manifests, versions.json)

Backwards compatibility: the ESP32-C6 Standalone image keeps its historical
file names (`ha_valve_regulator-esp32c6-merged.bin`, `manifest.json`,
`firmware/ha_valve_regulator-esp32c6.bin`) and old GitHub Releases that only
ship that single asset are still listed (as Standalone only).
"""

import datetime
import hashlib
import json
import os
import re
import shutil
import sys
import urllib.request
from pathlib import Path

TARGETS = [
    {
        "id": "c6-standalone",
        "chip": "ESP32-C6",
        "name": "Zigbee Valve Regulator Coordinator (ESP32-C6)",
        "merged": "ha_valve_regulator-esp32c6-merged.bin",
        # Historical asset names that old releases may carry.
        "aliases": ["ha_valve_regulator-esp32c6.bin"],
        "manifest": "manifest.json",
        "pages_bin": "ha_valve_regulator-esp32c6.bin",
        # Individual release assets (historical, unprefixed names).
        "parts": {
            "app": "ha_valve_regulator.bin",
            "bootloader": "bootloader.bin",
            "partition-table": "partition-table.bin",
        },
    },
    {
        "id": "c6-companion",
        "chip": "ESP32-C6",
        "name": "Zigbee Valve Regulator Coordinator (ESP32-C6 Companion UART)",
        "merged": "ha_valve_regulator-esp32c6-companion-merged.bin",
        "aliases": [],
        "manifest": "manifest-c6-companion.json",
        "pages_bin": "ha_valve_regulator-esp32c6-companion.bin",
        "parts": {
            "app": "ha_valve_regulator-esp32c6-companion.bin",
            "bootloader": "bootloader-esp32c6-companion.bin",
            "partition-table": "partition-table-esp32c6-companion.bin",
        },
    },
    {
        "id": "c3-companion",
        "chip": "ESP32-C3",
        "name": "Zigbee Valve Web Companion (ESP32-C3)",
        "merged": "ha_valve_regulator-esp32c3-web-companion-merged.bin",
        "aliases": [],
        "manifest": "manifest-c3-companion.json",
        "pages_bin": "ha_valve_regulator-esp32c3-web-companion.bin",
        "parts": {
            "app": "ha_valve_regulator-esp32c3-web-companion.bin",
            "bootloader": "bootloader-esp32c3-web-companion.bin",
            "partition-table": "partition-table-esp32c3-web-companion.bin",
        },
    },
]

DIST = Path("dist")
SAFE_TAG_RE = re.compile(r"[A-Za-z0-9._-]+")


def build_manifest(target, version, part_path):
    return {
        "name": target["name"],
        "version": version,
        "new_install_prompt_erase": True,
        "builds": [
            {
                "chipFamily": target["chip"],
                "parts": [{"path": part_path, "offset": 0}],
            }
        ],
    }


def write_json(path, data):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        json.dump(data, f, indent=2)
        f.write("\n")


def require_dist_image(target):
    src = DIST / target["merged"]
    if not src.is_file():
        sys.exit(f"Missing build output: {src}")
    return src


# ── release ────────────────────────────────────────────────────────────────


def cmd_release():
    ref_name = os.environ.get("GITHUB_REF_NAME", "")
    version = ref_name[1:] if ref_name.startswith("v") else (ref_name or "dev")
    out = Path("release-assets")
    out.mkdir(exist_ok=True)

    for target in TARGETS:
        shutil.copy2(require_dist_image(target), out / target["merged"])
        for key, asset_name in target["parts"].items():
            shutil.copy2(DIST / "parts" / target["id"] / f"{key}.bin", out / asset_name)
        write_json(
            out / target["manifest"],
            build_manifest(target, version, target["merged"]),
        )

    lines = []
    for p in sorted(out.glob("*.bin")):
        lines.append(f"{hashlib.sha256(p.read_bytes()).hexdigest()}  {p.name}")
    (out / "SHA256SUMS.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"Prepared {len(list(out.iterdir()))} release asset(s) in {out}/")


# ── pages ──────────────────────────────────────────────────────────────────


def http_get(url, headers, timeout):
    req = urllib.request.Request(url, headers=headers)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.read()


def version_entry(vid, label, channel, date, release_url, targets):
    entry = {
        "id": vid,
        "label": label,
        "channel": channel,
        "date": date,
        "releaseUrl": release_url,
        "targets": targets,
    }
    # Legacy (pre multi-target) fields: ESP32-C6 Standalone build.
    legacy = targets.get("c6-standalone")
    if legacy:
        entry["manifest"] = legacy["manifest"]
        entry["binary"] = legacy["binary"]
    return entry


def mirror_release(rel, site, headers, token):
    """Mirror every known merged asset of a GitHub Release same-origin."""
    tag = rel.get("tag_name") or ""
    if rel.get("draft") or not tag or not SAFE_TAG_RE.fullmatch(tag):
        return None

    assets = rel.get("assets") or []
    targets_out = {}
    for target in TARGETS:
        names = [target["merged"], *target["aliases"]]
        asset = next((a for a in assets if a.get("name") in names), None)
        if not asset:
            continue
        rel_dir = site / "firmware" / tag / target["id"]
        rel_dir.mkdir(parents=True, exist_ok=True)
        dl_headers = {
            "Accept": "application/octet-stream",
            "User-Agent": headers["User-Agent"],
        }
        if token:
            dl_headers["Authorization"] = f"Bearer {token}"
        try:
            data = http_get(asset["url"], dl_headers, 60)
        except Exception as exc:  # noqa: BLE001 - best-effort mirroring
            print(f"Warning: failed to download {asset.get('name')} for {tag}: {exc}")
            continue
        (rel_dir / "firmware.bin").write_bytes(data)
        write_json(
            rel_dir / "manifest.json",
            build_manifest(target, tag.lstrip("v"), "firmware.bin"),
        )
        targets_out[target["id"]] = {
            "manifest": f"firmware/{tag}/{target['id']}/manifest.json",
            "binary": f"firmware/{tag}/{target['id']}/firmware.bin",
        }

    if not targets_out:
        return None

    repo = os.environ["GITHUB_REPOSITORY"]
    is_pre = bool(rel.get("prerelease"))
    return version_entry(
        tag,
        f"{tag} (Pre-release)" if is_pre else tag,
        "dev" if is_pre else "release",
        (rel.get("published_at") or rel.get("created_at") or "")[:10],
        rel.get("html_url") or f"https://github.com/{repo}/releases/tag/{tag}",
        targets_out,
    )


def cmd_pages():
    repo = os.environ["GITHUB_REPOSITORY"]
    token = os.environ.get("GH_TOKEN", "")
    ref_type = os.environ.get("GITHUB_REF_TYPE", "")
    ref_name = os.environ.get("GITHUB_REF_NAME", "")
    sha = os.environ.get("GITHUB_SHA", "")
    sha_short = sha[:7]
    today = datetime.date.today().isoformat()

    site = Path("_site")
    (site / "firmware").mkdir(parents=True, exist_ok=True)
    shutil.copytree("docs", site, dirs_exist_ok=True)

    if ref_type == "tag":
        fw_version = ref_name[1:] if ref_name.startswith("v") else ref_name
    else:
        fw_version = sha_short

    # Current CI build: all three firmware images + their manifests at the site root.
    current_targets = {}
    for target in TARGETS:
        shutil.copy2(
            require_dist_image(target), site / "firmware" / target["pages_bin"]
        )
        write_json(
            site / target["manifest"],
            build_manifest(target, fw_version, f"firmware/{target['pages_bin']}"),
        )
        current_targets[target["id"]] = {
            "manifest": target["manifest"],
            "binary": f"firmware/{target['pages_bin']}",
        }

    headers = {
        "Accept": "application/vnd.github+json",
        "User-Agent": "esp32-dynamic-zigbee-coordinator-pages",
    }
    if token:
        headers["Authorization"] = f"Bearer {token}"

    try:
        releases = json.loads(
            http_get(
                f"https://api.github.com/repos/{repo}/releases?per_page=10",
                headers,
                20,
            ).decode("utf-8")
        )
    except Exception as exc:  # noqa: BLE001 - Pages must still deploy
        print(f"Warning: could not fetch GitHub releases: {exc}")
        releases = []

    versions = []
    seen_tags = set()
    for rel in releases:
        entry = mirror_release(rel, site, headers, token)
        if entry:
            versions.append(entry)
            seen_tags.add(entry["id"])

    if ref_type == "tag" and ref_name not in seen_tags:
        versions.insert(
            0,
            version_entry(
                ref_name,
                ref_name,
                "release",
                today,
                f"https://github.com/{repo}/releases/tag/{ref_name}",
                current_targets,
            ),
        )
    elif ref_type != "tag":
        versions.append(
            version_entry(
                f"dev-{sha_short}",
                f"Development ({ref_name} @ {sha_short})",
                "dev",
                today,
                f"https://github.com/{repo}/commit/{sha}",
                current_targets,
            )
        )

    write_json(site / "versions.json", {"versions": versions})
    print(f"Generated _site/versions.json with {len(versions)} version(s).")


def main():
    cmds = {"release": cmd_release, "pages": cmd_pages}
    if len(sys.argv) != 2 or sys.argv[1] not in cmds:
        sys.exit(f"usage: {sys.argv[0]} {{{'|'.join(cmds)}}}")
    cmds[sys.argv[1]]()


if __name__ == "__main__":
    main()
