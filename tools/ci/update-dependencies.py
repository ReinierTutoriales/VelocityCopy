#!/usr/bin/env python3
"""Resolve stable dependency pins and optionally integrate a validated release."""

import argparse
import base64
import datetime
import difflib
import functools
import hashlib
import io
import json
import re
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import xml.etree.ElementTree as ET
import zipfile
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parents[2]
REPO = "ReinierTutoriales/VelocityCopy"
PROJECT = "src/ui/VelocityCopy.UI/VelocityCopy.UI.vcxproj"
VERSION_HEADER = "src/ui/VelocityCopy.UI/Version.h"
CMAKE_FILE = "CMakeLists.txt"
CHANGELOG_FILE = "CHANGELOG.md"
VERSION = re.compile(r"[0-9]+(?:\.[0-9]+){1,3}")
ACTION_USE = re.compile(
    r"(?m)^\s*-?\s*uses:\s*([A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+)(?:/[^\s@]+)?@([a-f0-9]{40}|v[0-9.]+)(?:\s+#\s*(v[0-9.]+))?\s*$"
)
NSIS_RSS = "https://sourceforge.net/projects/nsis/rss?path=/NSIS%203"


def run(*args, cwd=ROOT):
    return subprocess.check_output(args, cwd=cwd, text=True).strip()


def api(path, cwd=ROOT, method="GET", fields=()):
    args = ["gh", "api"]
    if method != "GET":
        args.extend(["-X", method])
    for key, value in fields:
        args.extend(["-f", f"{key}={value}"])
    args.append(path)
    return json.loads(run(*args, cwd=cwd))


def release(repo):
    data = api(f"repos/{repo}/releases/latest")
    if data["draft"] or data["prerelease"]:
        raise ValueError(f"Expected a stable release from {repo}")
    return data


@functools.cache
def download(url, retries=3):
    request = urllib.request.Request(url, headers={"User-Agent": "VelocityCopy dependency updater"})
    for attempt in range(retries + 1):
        try:
            with urllib.request.urlopen(request, timeout=30) as response:
                return response.read()
        except urllib.error.HTTPError as error:
            if error.code not in (429, 500, 502, 503, 504) or attempt == retries:
                raise
            retry_after = error.headers.get("Retry-After") if error.headers else None
            delay = int(retry_after) if retry_after and retry_after.isdigit() else 2 ** attempt
            time.sleep(min(delay, 60))
        except (urllib.error.URLError, TimeoutError):
            if attempt == retries:
                raise
            time.sleep(2 ** attempt)


def numbers(version):
    return tuple(map(int, version.lstrip("v").split(".")))


def nuget_versions(package):
    endpoint = f"https://api.nuget.org/v3-flatcontainer/{package.lower()}/index.json"
    values = json.loads(download(endpoint))["versions"]
    stable = {version for version in values if VERSION.fullmatch(version)}
    if not stable:
        raise ValueError(f"No stable NuGet versions for {package}")
    return stable


def project_update(text):
    refs = ET.fromstring(text).findall("./{*}ItemGroup/{*}PackageReference")
    pins = {ref.attrib["Include"]: ref.attrib["Version"] for ref in refs}
    versions = {package: nuget_versions(package) for package in pins}
    sdk = [package for package in pins if package.startswith("Microsoft.WindowsAppSDK.")]
    if not sdk:
        raise ValueError("No Windows App SDK component pins found")
    shared = set.intersection(*(versions[package] for package in sdk))
    if not shared:
        raise ValueError("No shared stable version across the Windows App SDK components")
    for package, current in pins.items():
        candidate = max(shared if package in sdk else versions[package], key=numbers)
        if numbers(candidate) > numbers(current):
            old = f'Include="{package}" Version="{current}"'
            if text.count(old) != 1:
                raise ValueError(f"Unexpected PackageReference format: {package}")
            text = text.replace(old, f'Include="{package}" Version="{candidate}"')
    return text


def cmake_update(workflows, output):
    version = release("Kitware/CMake")["tag_name"].removeprefix("v")
    if not VERSION.fullmatch(version):
        raise ValueError(f"Invalid CMake release version: {version}")
    pins = set()
    for text in workflows.values():
        pins.update(re.findall(r"Install verified CMake ([0-9.]+)", text))
    if len(pins) != 1:
        raise ValueError(f"Expected one CMake pin, found {sorted(pins)}")
    current = pins.pop()
    if numbers(version) <= numbers(current):
        return
    url = f"https://github.com/Kitware/CMake/releases/download/v{version}/cmake-{version}-SHA-256.txt"
    archive = f"cmake-{version}-windows-x86_64.zip"
    checksums = download(url).decode("ascii")
    matches = re.findall(rf"(?mi)^([0-9a-f]{{64}})\s+\*?{re.escape(archive)}$", checksums)
    if len(matches) != 1:
        raise ValueError(f"Expected one official checksum for {archive}")
    for path, text in workflows.items():
        count = text.count(f"Install verified CMake {current}")
        if not count:
            continue
        text, versions = re.subn(rf"(\$version = '){re.escape(current)}(')", rf"\g<1>{version}\2", text)
        text, hashes = re.subn(
            r"(?<=Hash -ne ')[0-9a-f]{64}(?='\) \{ throw 'CMake SHA256 mismatch')",
            matches[0].lower(), text,
        )
        if count != versions or count != hashes:
            raise ValueError(f"Inconsistent CMake version or checksum pins in {path}")
        output[path] = text.replace(f"Install verified CMake {current}", f"Install verified CMake {version}")


def nsis_update(workflows, output):
    pkg_path = ".github/workflows/package.yml"
    if pkg_path not in workflows:
        return
    text = output.get(pkg_path, workflows[pkg_path])
    ver_match = re.search(r'(?m)^\s*\$version = "([0-9]+(?:\.[0-9]+)+)"\s*$', text)
    hash_match = re.search(r'(?m)^\s*\$expected = "([0-9a-f]{64})"\s*$', text)
    if not ver_match or not hash_match:
        raise ValueError(f"Expected NSIS version and SHA-256 pins in {pkg_path}")
    current = ver_match.group(1)
    old_hash = hash_match.group(1)

    rss_root = ET.fromstring(download(NSIS_RSS))
    candidates = set()
    for item in rss_root.findall("./channel/item"):
        title = item.findtext("title") or ""
        link = item.findtext("link") or ""
        for source in (title, link):
            m = re.search(r"/NSIS(?:%20| )3/([0-9]+(?:\.[0-9]+)+)/nsis-\1\.zip", source)
            if m and VERSION.fullmatch(m.group(1)):
                candidates.add(m.group(1))
    if not candidates:
        raise ValueError("No stable NSIS 3.x releases found in SourceForge RSS")
    latest = max(candidates, key=numbers)
    if numbers(latest) <= numbers(current):
        return

    url = f"https://downloads.sourceforge.net/project/nsis/NSIS%203/{latest}/nsis-{latest}.zip"
    archive_bytes = download(url)
    with zipfile.ZipFile(io.BytesIO(archive_bytes)) as zf:
        if not any(PurePosixPath(name).name.lower() == "makensis.exe" for name in zf.namelist()):
            raise ValueError(f"Downloaded NSIS {latest} archive does not contain makensis.exe")
    new_hash = hashlib.sha256(archive_bytes).hexdigest()

    updated, n_path = re.subn(
        rf"(\$\{{\{{\s*runner\.temp\s*\}}\}}/nsis-){re.escape(current)}(\.zip)",
        rf"\g<1>{latest}\2",
        text,
    )
    updated, n_key = re.subn(
        rf"(key:\s*nsis-){re.escape(current)}(-\$\{{\{{\s*matrix\.arch\s*\}}\}}-){re.escape(old_hash)}",
        rf"\g<1>{latest}\g<2>{new_hash}",
        updated,
    )
    updated, n_ver = re.subn(
        rf'(?m)^(\s*\$version = "){re.escape(current)}("\s*)$',
        rf"\g<1>{latest}\2",
        updated,
    )
    updated, n_hash = re.subn(
        rf'(?m)^(\s*\$expected = "){re.escape(old_hash)}("\s*)$',
        rf"\g<1>{new_hash}\2",
        updated,
    )
    if (n_path, n_key, n_ver, n_hash) != (1, 1, 1, 1):
        raise ValueError(f"Inconsistent NSIS pin replacements in {pkg_path}: {(n_path, n_key, n_ver, n_hash)}")
    output[pkg_path] = updated


def resolve():
    workflows = {str(path.relative_to(ROOT)): path.read_text() for path in sorted(
        (ROOT / ".github/workflows").glob("*.yml")
    )}
    before = {**workflows, PROJECT: (ROOT / PROJECT).read_text()}
    after = {**before, PROJECT: project_update(before[PROJECT])}
    cmake_update(workflows, after)
    nsis_update(workflows, after)

    actions = {match.group(1) for text in workflows.values() for match in ACTION_USE.finditer(text)}
    for action in sorted(actions):
        tag = release(action)["tag_name"]
        if not re.fullmatch(r"v[0-9]+(?:\.[0-9]+){0,3}", tag):
            raise ValueError(f"Unexpected stable tag for {action}: {tag}")
        sha = api(f"repos/{action}/commits/{tag}")["sha"]
        if not re.fullmatch(r"[0-9a-f]{40}", sha):
            raise ValueError(f"Invalid commit SHA for {action}")
        pattern = rf"(?m)(uses:\s*{re.escape(action)}(?:/[^\s@]+)?@)([a-f0-9]{{40}}|v[0-9.]+)(?: +# (v[0-9.]+))?$"

        def pin(match):
            current = match[3] or match[2]
            if match[2] == sha or (current.startswith("v") and numbers(current) > numbers(tag)):
                return match[0]
            return f"{match[1]}{sha} # {tag}"

        for path in workflows:
            after[path] = re.sub(pattern, pin, after[path])
    return {path: (before[path], text) for path, text in after.items() if before[path] != text}


def summarize_changes(changes):
    details = []
    if PROJECT in changes:
        old_refs = dict(re.findall(r'Include="([^"]+)" Version="([^"]+)"', changes[PROJECT][0]))
        new_refs = dict(re.findall(r'Include="([^"]+)" Version="([^"]+)"', changes[PROJECT][1]))
        for pkg, new_ver in new_refs.items():
            if old_refs.get(pkg) != new_ver:
                details.append(f"{pkg} {new_ver}")
    for path, (old_text, new_text) in changes.items():
        if not path.startswith(".github/workflows/"):
            continue
        m_cmake = re.search(r"\$version = '([0-9.]+)'", new_text)
        old_cmake = re.search(r"\$version = '([0-9.]+)'", old_text)
        if m_cmake and old_cmake and m_cmake.group(1) != old_cmake.group(1):
            entry = f"CMake {m_cmake.group(1)}"
            if entry not in details:
                details.append(entry)
        m_nsis = re.search(r'\$version = "([0-9.]+)"', new_text)
        old_nsis = re.search(r'\$version = "([0-9.]+)"', old_text)
        if m_nsis and old_nsis and m_nsis.group(1) != old_nsis.group(1):
            entry = f"NSIS {m_nsis.group(1)}"
            if entry not in details:
                details.append(entry)
        old_actions = {m.group(1): (m.group(3) or m.group(2)) for m in ACTION_USE.finditer(old_text)}
        for m in ACTION_USE.finditer(new_text):
            ver = m.group(3) or m.group(2)
            if old_actions.get(m.group(1)) != ver:
                entry = f"{m.group(1)} {ver}"
                if entry not in details:
                    details.append(entry)
    return details or ["pinned dependencies"]


def prepare_release(changes, root=ROOT, today=None):
    version_path = root / VERSION_HEADER
    cmake_path = root / CMAKE_FILE
    changelog_path = root / CHANGELOG_FILE

    vh_old = version_path.read_text()
    major = re.search(r"#define VELOCITYCOPY_VERSION_MAJOR\s+(\d+)", vh_old)
    minor = re.search(r"#define VELOCITYCOPY_VERSION_MINOR\s+(\d+)", vh_old)
    patch = re.search(r"#define VELOCITYCOPY_VERSION_PATCH\s+(\d+)", vh_old)
    if not (major and minor and patch):
        raise ValueError(f"Could not parse version macros in {VERSION_HEADER}")
    old_version = f"{major.group(1)}.{minor.group(1)}.{patch.group(1)}"
    new_patch = int(patch.group(1)) + 1
    new_version = f"{major.group(1)}.{minor.group(1)}.{new_patch}"

    vh_new, n_patch = re.subn(
        r"(#define VELOCITYCOPY_VERSION_PATCH\s+)\d+",
        rf"\g<1>{new_patch}",
        vh_old,
    )
    vh_new, n_str = re.subn(
        rf'(#define VELOCITYCOPY_VERSION_STRING\s+"){re.escape(old_version)}\.0(")',
        rf"\g<1>{new_version}.0\2",
        vh_new,
    )
    if (n_patch, n_str) != (1, 1):
        raise ValueError(f"Unexpected format in {VERSION_HEADER}")

    cmake_old = cmake_path.read_text()
    cmake_new, n_cmake = re.subn(
        rf"(project\(VelocityCopy VERSION ){re.escape(old_version)}( LANGUAGES CXX\))",
        rf"\g<1>{new_version}\2",
        cmake_old,
    )
    if n_cmake != 1:
        raise ValueError(f"Unexpected project(VelocityCopy VERSION ...) format in {CMAKE_FILE}")

    changelog_old = changelog_path.read_text()
    if not changelog_old.startswith("# Changelog\n\n"):
        raise ValueError(f"Unexpected header in {CHANGELOG_FILE}")
    date_str = (today or datetime.date.today()).isoformat()
    summary = ", ".join(summarize_changes(changes))
    entry = f"## {new_version} — {date_str}\n\n- Update {summary}.\n\n"
    changelog_new = "# Changelog\n\n" + entry + changelog_old[len("# Changelog\n\n"):]

    changes[VERSION_HEADER] = (vh_old, vh_new)
    changes[CMAKE_FILE] = (cmake_old, cmake_new)
    changes[CHANGELOG_FILE] = (changelog_old, changelog_new)
    return new_version


def build_patch(changes):
    return "".join(
        "".join(
            difflib.unified_diff(
                old.splitlines(True),
                new.splitlines(True),
                fromfile=f"a/{path}",
                tofile=f"b/{path}",
            )
        )
        for path, (old, new) in changes.items()
    )


def create_update_pr(patch, title, body):
    owner = api("user")
    if owner["login"] != REPO.split("/")[0]:
        raise ValueError("Sign in to GitHub CLI as the repository owner to open the update PR")
    base = run("git", "rev-parse", "HEAD")
    if api(f"repos/{REPO}/git/ref/heads/main")["object"]["sha"] != base:
        raise ValueError("Run from the latest main commit")
    branch = "maintenance/dependencies-" + hashlib.sha256((base + patch).encode()).hexdigest()[:12]
    query = ("gh", "pr", "list", "--repo", REPO, "--head", branch, "--json", "url", "--jq", ".[0].url // empty")
    if existing := run(*query):
        return existing, branch, api(f"repos/{REPO}/git/ref/heads/{branch}")["object"]["sha"]
    with tempfile.TemporaryDirectory(prefix="velocitycopy-dependencies-") as directory:
        run("git", "worktree", "add", "--detach", directory, base)
        try:
            subprocess.run(["git", "apply", "--index", "-"], cwd=directory, input=patch, text=True, check=True)
            run("git", "-c", f"user.name={owner['login']}", "-c",
                f"user.email={owner['id']}+{owner['login']}@users.noreply.github.com",
                "-c", "commit.gpgsign=false", "commit", "-m", title, cwd=directory)
            head_sha = run("git", "rev-parse", "HEAD", cwd=directory)
            remote = f"https://github.com/{REPO}.git"
            ref = f"refs/heads/{branch}"
            if run("git", "ls-remote", remote, ref, cwd=directory):
                run("git", "fetch", remote, ref, cwd=directory)
                if run("git", "rev-parse", "FETCH_HEAD^{tree}", cwd=directory) != run(
                    "git", "rev-parse", "HEAD^{tree}", cwd=directory
                ):
                    raise ValueError(f"Existing update branch has unexpected content: {branch}")
                head_sha = run("git", "rev-parse", "FETCH_HEAD", cwd=directory)
            else:
                run("git", "-c", "credential.helper=", "-c", "credential.helper=!gh auth git-credential",
                    "push", remote, f"HEAD:{ref}", cwd=directory)
            pr_url = run("gh", "pr", "create", "--repo", REPO, "--base", "main", "--head", branch,
                         "--title", title, "--body", body)
            return pr_url, branch, head_sha
        finally:
            run("git", "worktree", "remove", directory)


def submit(patch):
    pr_url, _, _ = create_update_pr(
        patch,
        "Update stable VelocityCopy dependencies",
        "Stable dependency pins resolved from upstream sources. Validate Windows CI and Windows Package before merging.",
    )
    print(pr_url)


def wait_for_runs(workflow_files, sha, event, branch=None, timeout_seconds=2400):
    deadline = time.monotonic() + timeout_seconds
    pending = set(workflow_files)
    while pending:
        if time.monotonic() > deadline:
            raise ValueError(f"Timed out waiting for {sorted(pending)} ({event}) on {sha}")
        for wf in list(pending):
            query = f"repos/{REPO}/actions/workflows/{wf}/runs?head_sha={sha}&event={event}&per_page=10"
            if branch:
                query += f"&branch={branch}"
            runs = api(query)["workflow_runs"]
            matching = [r for r in runs if r["head_sha"] == sha and (not branch or r["head_branch"] == branch)]
            if not matching:
                continue
            latest = matching[0]
            if latest["status"] != "completed":
                continue
            if latest["conclusion"] != "success":
                raise ValueError(f"Workflow {wf} ({event}) failed on {sha}: {latest['html_url']}")
            pending.remove(wf)
        if pending:
            time.sleep(20)


def resume_release(version, sha):
    """Publish an already integrated version using its exact Windows build artifacts."""
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", version) or not re.fullmatch(r"[0-9a-f]{40}", sha):
        raise ValueError("Resume requires a version like 1.5.4 and a full commit SHA")
    repo = f"repos/{REPO}"
    if api(f"{repo}/compare/{sha}...main")["status"] not in ("identical", "ahead"):
        raise ValueError(f"Commit {sha} is not on main")
    header = base64.b64decode(api(f"{repo}/contents/{VERSION_HEADER}?ref={sha}")["content"]).decode()
    if f'#define VELOCITYCOPY_VERSION_STRING "{version}.0"' not in header.splitlines():
        raise ValueError(f"Version {version} does not match {VERSION_HEADER} on {sha}")

    tag = f"refs/tags/v{version}"
    for ref in api(f"{repo}/git/matching-refs/tags/v{version}"):
        if ref["ref"] != tag:
            continue
        if ref["object"]["sha"] != sha:
            raise ValueError(f"Tag v{version} points to a different commit")
        published = api(f"{repo}/releases/tags/v{version}")
        if published["draft"] or published["prerelease"]:
            raise ValueError(f"Release v{version} already exists as a draft or prerelease")
        print(f"Already published: {published['html_url']}")
        return

    wait_for_runs(("ci.yml", "package.yml"), sha, "push", branch="main")
    title = f"Release {version} ({sha})"
    runs = api(f"{repo}/actions/workflows/release.yml/runs?branch=main&event=workflow_dispatch&per_page=30")
    for job in runs["workflow_runs"]:
        if job["display_title"] == title and (
            job["status"] != "completed" or job["conclusion"] == "success"
        ):
            print(f"Release already requested: {job['html_url']}")
            return
    run("gh", "workflow", "run", "release.yml", "--repo", REPO, "--ref", "main",
        "-f", f"version={version}", "-f", f"sha={sha}")
    print(f"Dispatched release.yml for {version} ({sha})")


def integrate(patch, new_version):
    pr_url, branch, head_sha = create_update_pr(
        patch,
        f"Update dependencies and prepare {new_version}",
        f"Automated stable dependency update and release preparation for VelocityCopy {new_version}.",
    )
    print(f"Opened PR: {pr_url}")
    wait_for_runs(("attribution-guard.yml", "ci.yml", "package.yml"), head_sha, "pull_request")
    print(f"To resume after main advances: --resume {new_version} {head_sha}", flush=True)
    api(f"repos/{REPO}/git/refs/heads/main", method="PATCH", fields=[("sha", head_sha)])
    subprocess.run(["gh", "api", "-X", "DELETE", f"repos/{REPO}/git/refs/heads/{branch}"], check=False)
    resume_release(new_version, head_sha)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--apply", action="store_true", help="write updates into the clean local checkout")
    modes.add_argument("--submit", action="store_true", help="open a dependency PR from the latest main")
    modes.add_argument("--integrate", action="store_true", help="prepare version, validate PR, fast-forward main, and dispatch release")
    modes.add_argument("--resume", nargs=2, metavar=("VERSION", "SHA"),
                       help="resume publication of an already integrated version")
    args = parser.parse_args()
    if args.resume:
        resume_release(*args.resume)
        return
    if run("git", "status", "--porcelain"):
        raise ValueError("Use a clean checkout to calculate dependency updates")
    changes = resolve()
    if not changes:
        print("All managed dependencies are current.", file=sys.stderr)
        return
    if args.integrate:
        new_version = prepare_release(changes)
        patch = build_patch(changes)
        integrate(patch, new_version)
    elif args.submit:
        submit(build_patch(changes))
    elif args.apply:
        for path, (_, text) in changes.items():
            (ROOT / path).write_text(text)
    else:
        print(build_patch(changes), end="")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"Dependency update failed: {error}") from error
