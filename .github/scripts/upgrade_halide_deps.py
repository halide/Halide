#!/usr/bin/env python3
# /// script
# requires-python = ">=3.12"
# dependencies = ["packaging>=24"]
# ///
"""Upgrade all Halide-index dependencies across uv.lock and workspace builds.

Discovers every package mapped to the ``halide`` index in root
``pyproject.toml`` ``[tool.uv.sources]``:

1. Runs ``uv lock -P <pkg> ...`` to upgrade locked Halide-index packages
   (e.g. ``halide-llvm``, ``halide-zlib``, ``halide-v8``).
2. Queries the ``halide`` PEP 503 simple index and bumps exact ``==`` pins for
   Halide-index packages in workspace members' ``[build-system].requires``
   (e.g. ``halide-flatbuffers``, ``halide-wabt`` in
   ``python_bindings/halide-bin/pyproject.toml``).
3. Computes commit and PR metadata summarizing all upgraded packages.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tomllib
import urllib.request
from collections.abc import Callable, Iterable, Mapping
from dataclasses import dataclass
from html.parser import HTMLParser
from pathlib import Path
from typing import Any
from urllib.parse import unquote

from packaging.requirements import Requirement
from packaging.utils import canonicalize_name
from packaging.version import InvalidVersion, Version

HALIDE_INDEX_NAME = "halide"
PIP_CI_PACKAGES = frozenset(
    {
        "halide-flatbuffers",
        "halide-llvm",
        "halide-wabt",
        "halide-zlib",
    }
)


@dataclass(frozen=True)
class PackageChange:
    name: str
    location: str
    old_versions: tuple[str, ...]
    new_versions: tuple[str, ...]


class _SimpleIndexParser(HTMLParser):
    """Extract href targets and link labels from a PEP 503 HTML simple index."""

    def __init__(self) -> None:
        super().__init__()
        self._in_anchor = False
        self._current_href: str | None = None
        self._current_text: list[str] = []
        self.links: list[tuple[str, str]] = []

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        if tag.lower() == "a":
            self._in_anchor = True
            self._current_href = dict(attrs).get("href")
            self._current_text = []

    def handle_data(self, data: str) -> None:
        if self._in_anchor:
            self._current_text.append(data)

    def handle_endtag(self, tag: str) -> None:
        if tag.lower() == "a" and self._in_anchor:
            href = self._current_href or ""
            text = "".join(self._current_text).strip()
            self.links.append((href, text))
            self._in_anchor = False
            self._current_href = None
            self._current_text = []


def _uses_index(source: Any, index_name: str) -> bool:
    if isinstance(source, dict):
        return source.get("index") == index_name
    if isinstance(source, list):
        return any(
            isinstance(entry, dict) and entry.get("index") == index_name
            for entry in source
        )
    return False


def load_halide_index_config(
    pyproject_text: str,
) -> tuple[str, set[str], list[str]]:
    """Return (index_url, halide_packages, workspace_member_patterns)."""
    data = tomllib.loads(pyproject_text)
    uv_cfg = data.get("tool", {}).get("uv", {})

    index_url: str | None = None
    for entry in uv_cfg.get("index", []):
        if entry.get("name") == HALIDE_INDEX_NAME:
            index_url = entry.get("url")
            break
    if not index_url:
        raise RuntimeError(
            f"Could not find [[tool.uv.index]] entry named {HALIDE_INDEX_NAME!r} "
            "in pyproject.toml"
        )

    sources = uv_cfg.get("sources", {})
    packages = {
        canonicalize_name(name)
        for name, spec in sources.items()
        if _uses_index(spec, HALIDE_INDEX_NAME)
    }

    members = list(uv_cfg.get("workspace", {}).get("members", []))
    return index_url, packages, members


def workspace_member_pyprojects(repo_root: Path, patterns: Iterable[str]) -> list[Path]:
    """Return sorted workspace member pyproject.toml paths relative to repo_root."""
    found: set[Path] = set()
    for pattern in patterns:
        for member_dir in repo_root.glob(pattern):
            candidate = member_dir / "pyproject.toml"
            if candidate.is_file():
                found.add(candidate.relative_to(repo_root))
    return sorted(found)


def _sort_versions(versions: Iterable[str]) -> tuple[str, ...]:
    def key(raw: str) -> tuple[int, Any]:
        try:
            return (0, Version(raw))
        except InvalidVersion:
            return (1, raw)

    return tuple(sorted(set(versions), key=key))


def locked_versions(lock_text: str, packages: set[str]) -> dict[str, tuple[str, ...]]:
    """Extract sorted locked versions per Halide-index package from uv.lock."""
    data = tomllib.loads(lock_text)
    found: dict[str, list[str]] = {}
    for pkg in data.get("package", []):
        name = canonicalize_name(pkg.get("name", ""))
        version = pkg.get("version")
        if name in packages and isinstance(version, str):
            found.setdefault(name, []).append(version)
    return {name: _sort_versions(vers) for name, vers in sorted(found.items())}


def build_system_pins(
    pyproject_text: str, packages: set[str]
) -> dict[str, tuple[str, str]]:
    """Return exact == pins in [build-system].requires for target packages.

    Maps canonical package name -> (original requirement string, pinned version).
    """
    data = tomllib.loads(pyproject_text)
    requires = data.get("build-system", {}).get("requires", [])
    pins: dict[str, tuple[str, str]] = {}
    for req_str in requires:
        req = Requirement(req_str)
        name = canonicalize_name(req.name)
        if name not in packages:
            continue
        specs = list(req.specifier)
        if (
            len(specs) == 1
            and specs[0].operator == "=="
            and not specs[0].version.endswith(".*")
        ):
            pins[name] = (req_str, specs[0].version)
    return pins


def parse_wheel_versions(html: str, package_name: str) -> list[Version]:
    """Parse PEP 440 versions for wheel files of package_name from PEP 503 HTML."""
    parser = _SimpleIndexParser()
    parser.feed(html)
    target = canonicalize_name(package_name)
    versions: set[Version] = set()
    for href, text in parser.links:
        candidates = []
        if text:
            candidates.append(text)
        if href:
            basename = unquote(
                href.split("#", 1)[0].split("?", 1)[0].rsplit("/", 1)[-1]
            )
            candidates.append(basename)
        for filename in candidates:
            if not filename.endswith(".whl"):
                continue
            parts = filename[:-4].split("-")
            if len(parts) < 5:
                continue
            if canonicalize_name(parts[0]) != target:
                continue
            try:
                versions.add(Version(parts[1]))
            except InvalidVersion:
                continue
            break
    return sorted(versions)


def fetch_index_versions(
    index_url: str, package_name: str, *, timeout: float = 30.0
) -> list[Version]:
    """Fetch available wheel versions for package_name from a PEP 503 simple index."""
    url = f"{index_url.rstrip('/')}/{canonicalize_name(package_name)}/"
    request = urllib.request.Request(url, headers={"User-Agent": "halide-deps-updater"})
    with urllib.request.urlopen(request, timeout=timeout) as response:
        html = response.read().decode("utf-8", errors="replace")
    return parse_wheel_versions(html, package_name)


def select_latest_version(current: str, candidates: Iterable[Version]) -> str | None:
    """Return the newest strictly greater compatible version, or None.

    Prereleases and dev releases are ignored unless the current pin is itself
    a prerelease.
    """
    current_ver = Version(current)
    allow_prerelease = current_ver.is_prerelease
    eligible = [ver for ver in candidates if allow_prerelease or not ver.is_prerelease]
    if not eligible:
        return None
    best = max(eligible)
    return str(best) if best > current_ver else None


def _replace_pinned_version(req_str: str, old_version: str, new_version: str) -> str:
    """Replace the exact ==old_version token in a PEP 508 requirement string."""
    pattern = re.compile(rf"(==\s*){re.escape(old_version)}(?=$|[\s;,])")
    updated, count = pattern.subn(rf"\g<1>{new_version}", req_str, count=1)
    if count != 1:
        raise RuntimeError(
            f"Could not locate =={old_version} in requirement {req_str!r}"
        )
    return updated


def update_build_system_requires_text(
    text: str,
    updates: Mapping[str, tuple[str, str, str]],
) -> str:
    """Update exact requirement pins in [build-system].requires preserving formatting.

    ``updates`` maps canonical package name -> (old_req_str, old_version, new_version).
    """
    if not updates:
        return text

    old_data = tomllib.loads(text)

    header_match = re.search(r"(?m)^\[build-system\]\s*$", text)
    if not header_match:
        raise RuntimeError("Could not find [build-system] section in pyproject.toml")
    section_start = header_match.start()
    next_header = re.search(r"(?m)^\[[^\]]+\]\s*$", text[header_match.end() :])
    section_end = header_match.end() + next_header.start() if next_header else len(text)

    section = text[section_start:section_end]
    expected_replacements: dict[str, str] = {}
    for old_req_str, old_ver, new_ver in updates.values():
        new_req_str = _replace_pinned_version(old_req_str, old_ver, new_ver)
        expected_replacements[old_req_str] = new_req_str

        replaced = False
        for quote in ('"', "'"):
            needle = f"{quote}{old_req_str}{quote}"
            if needle in section:
                section = section.replace(needle, f"{quote}{new_req_str}{quote}", 1)
                replaced = True
                break
        if not replaced:
            raise RuntimeError(
                f"Could not find quoted requirement {old_req_str!r} in [build-system]"
            )

    new_text = text[:section_start] + section + text[section_end:]
    new_data = tomllib.loads(new_text)

    expected_data = tomllib.loads(text)
    expected_data["build-system"]["requires"] = [
        expected_replacements.get(req, req)
        for req in old_data["build-system"]["requires"]
    ]
    if new_data != expected_data:
        raise RuntimeError(
            "Safety check failed: TOML AST changed outside [build-system].requires"
        )
    return new_text


def snapshot_state(
    lock_text: str,
    member_texts: Mapping[str, str],
    packages: set[str],
) -> dict[tuple[str, str], tuple[str, ...]]:
    """Map (package_name, location) -> sorted tuple of versions."""
    state: dict[tuple[str, str], tuple[str, ...]] = {}
    for pkg, versions in locked_versions(lock_text, packages).items():
        state[(pkg, "uv.lock")] = versions
    for rel_path, text in sorted(member_texts.items()):
        for pkg, (_req_str, ver) in sorted(build_system_pins(text, packages).items()):
            state[(pkg, rel_path)] = (ver,)
    return state


def diff_states(
    before: Mapping[tuple[str, str], tuple[str, ...]],
    after: Mapping[tuple[str, str], tuple[str, ...]],
) -> list[PackageChange]:
    """Compute sorted PackageChange entries between two snapshots."""
    changes: list[PackageChange] = []
    for key in sorted(set(before) | set(after)):
        old_vers = before.get(key, ())
        new_vers = after.get(key, ())
        if old_vers != new_vers:
            pkg, location = key
            changes.append(PackageChange(pkg, location, old_vers, new_vers))
    return changes


def format_pr_metadata(changes: list[PackageChange], index_url: str) -> tuple[str, str]:
    """Return (title, markdown_body) describing a list of PackageChange items."""
    by_pkg: dict[str, list[PackageChange]] = {}
    for change in changes:
        by_pkg.setdefault(change.name, []).append(change)

    if len(by_pkg) == 1:
        (pkg, pkg_changes) = next(iter(by_pkg.items()))
        old_all = {v for c in pkg_changes for v in c.old_versions}
        new_all = _sort_versions(v for c in pkg_changes for v in c.new_versions)
        added = [v for v in new_all if v not in old_all] or list(new_all)
        title = f"Upgrade {pkg} to {', '.join(added)}"
    elif len(by_pkg) > 1:
        title = f"Upgrade Halide dependencies ({', '.join(sorted(by_pkg))})"
    else:
        title = "Update Halide dependencies in uv.lock"

    lines = [
        f"Automated upgrade of Halide PyPI dependencies (`{index_url}`).",
        "",
    ]
    if changes:
        lines.extend(
            [
                "| Package | Location | Previous | Updated |",
                "| --- | --- | --- | --- |",
            ]
        )
        for change in changes:
            old_str = (
                ", ".join(f"`{v}`" for v in change.old_versions)
                if change.old_versions
                else "_none_"
            )
            new_str = (
                ", ".join(f"`{v}`" for v in change.new_versions)
                if change.new_versions
                else "_removed_"
            )
            lines.append(
                f"| `{change.name}` | `{change.location}` | {old_str} | {new_str} |"
            )
    else:
        lines.append("Refreshed lockfile metadata via `uv lock`.")

    return title, "\n".join(lines) + "\n"


def git_show_file(repo_root: Path, ref: str, rel_path: str) -> str:
    result = subprocess.run(
        ["git", "-C", str(repo_root), "show", f"{ref}:{rel_path}"],
        check=True,
        capture_output=True,
        text=True,
    )
    return result.stdout


def upgrade_repo(
    repo_root: Path,
    *,
    base_ref: str | None = None,
    dry_run: bool = False,
    fetch_versions: Callable[[str, str], list[Version]] = fetch_index_versions,
    run_cmd: Callable[..., subprocess.CompletedProcess[Any]] = subprocess.run,
) -> dict[str, Any]:
    """Run all Halide dependency upgrades and return structured metadata."""
    root_pyproject = (repo_root / "pyproject.toml").read_text(encoding="utf-8")
    index_url, packages, member_patterns = load_halide_index_config(root_pyproject)
    member_paths = workspace_member_pyprojects(repo_root, member_patterns)

    lock_path = repo_root / "uv.lock"
    head_lock = lock_path.read_text(encoding="utf-8")
    head_members = {
        str(rel): (repo_root / rel).read_text(encoding="utf-8") for rel in member_paths
    }
    head_state = snapshot_state(head_lock, head_members, packages)

    if base_ref:
        base_lock = git_show_file(repo_root, base_ref, "uv.lock")
        base_members: dict[str, str] = {}
        for rel in member_paths:
            try:
                base_members[str(rel)] = git_show_file(repo_root, base_ref, str(rel))
            except subprocess.CalledProcessError:
                base_members[str(rel)] = ""
        base_state = snapshot_state(base_lock, base_members, packages)
    else:
        base_state = head_state

    # 1. Upgrade all Halide-index packages via `uv lock -P ...`.
    uv_cmd = ["uv", "lock", "--directory", str(repo_root)]
    if dry_run:
        uv_cmd.append("--dry-run")
    for pkg in sorted(packages):
        uv_cmd.extend(["-P", pkg])
    if packages:
        run_cmd(uv_cmd, check=True)

    # 2. Upgrade exact == pins in workspace members' [build-system].requires.
    updated_members: dict[str, str] = {}
    for rel_str, text in head_members.items():
        pins = build_system_pins(text, packages)
        updates: dict[str, tuple[str, str, str]] = {}
        for pkg, (req_str, current_ver) in sorted(pins.items()):
            candidates = fetch_versions(index_url, pkg)
            latest = select_latest_version(current_ver, candidates)
            if latest is not None:
                updates[pkg] = (req_str, current_ver, latest)
        new_text = update_build_system_requires_text(text, updates)
        updated_members[rel_str] = new_text
        if not dry_run and new_text != text:
            (repo_root / rel_str).write_text(new_text, encoding="utf-8")

    after_lock = lock_path.read_text(encoding="utf-8")
    after_state = snapshot_state(after_lock, updated_members, packages)

    lock_changed = after_lock != head_lock
    members_changed = any(
        updated_members[k] != head_members[k] for k in updated_members
    )
    changed = lock_changed or members_changed

    commit_changes = diff_states(head_state, after_state)
    pr_changes = diff_states(base_state, after_state)

    commit_title, _ = format_pr_metadata(commit_changes, index_url)
    pr_title, pr_body = format_pr_metadata(pr_changes, index_url)
    needs_pip_ci = any(c.name in PIP_CI_PACKAGES for c in pr_changes)

    return {
        "changed": changed,
        "commit_title": commit_title,
        "pr_title": pr_title,
        "pr_body": pr_body,
        "needs_pip_ci": needs_pip_ci,
        "commit_changes": commit_changes,
        "pr_changes": pr_changes,
    }


def write_github_output(path: Path, values: Mapping[str, str]) -> None:
    with path.open("a", encoding="utf-8") as fh:
        for key, value in values.items():
            if "\n" in value:
                raise ValueError(
                    f"Single-line GITHUB_OUTPUT expected for {key!r}, got newline"
                )
            fh.write(f"{key}={value}\n")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=Path.cwd(),
        help="Path to the Halide repository root (default: cwd).",
    )
    parser.add_argument(
        "--base-ref",
        default=None,
        help="Git ref to diff against for PR title/body (e.g. origin/main).",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Check for upgrades without writing pyproject.toml or uv.lock.",
    )
    parser.add_argument(
        "--body-file",
        type=Path,
        default=None,
        help="Write the generated PR body Markdown to this path.",
    )
    parser.add_argument(
        "--github-output",
        type=Path,
        default=None,
        help="Append workflow outputs (changed, commit-title, pr-title, needs-pip-ci).",
    )
    args = parser.parse_args(argv)

    result = upgrade_repo(
        args.repo_root.resolve(),
        base_ref=args.base_ref,
        dry_run=args.dry_run,
    )

    if args.body_file is not None:
        args.body_file.parent.mkdir(parents=True, exist_ok=True)
        args.body_file.write_text(result["pr_body"], encoding="utf-8")

    if args.github_output is not None:
        write_github_output(
            args.github_output,
            {
                "changed": "true" if result["changed"] else "false",
                "commit-title": result["commit_title"],
                "pr-title": result["pr_title"],
                "needs-pip-ci": "true" if result["needs_pip_ci"] else "false",
            },
        )

    if args.dry_run:
        if result["pr_changes"]:
            print(result["pr_title"])
            print()
            print(result["pr_body"], end="")
        else:
            print("No [build-system].requires pin upgrades available.")
    elif result["changed"]:
        print(result["pr_title"])
        print()
        print(result["pr_body"], end="")
    else:
        print("No Halide dependency upgrades available.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
