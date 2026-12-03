#!/usr/bin/env python3
"""Resolve stable dependency pins and optionally open a Windows validation PR."""

import argparse
import difflib
import hashlib
import json
import sys
from pathlib import Path
import re
import subprocess
import tempfile
import urllib.request
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[2]
REPO = "ReinierTutoriales/VelocityCopy"
PROJECT = "src/ui/VelocityCopy.UI/VelocityCopy.UI.vcxproj"
VERSION = re.compile(r"[0-9]+(?:\.[0-9]+){1,3}")
ACTIONS = {
    "actions/cache", "actions/checkout", "actions/download-artifact",
    "actions/upload-artifact", "microsoft/setup-msbuild",
}


def run(*args, cwd=ROOT):
    return subprocess.check_output(args, cwd=cwd, text=True).strip()


def api(path, cwd=ROOT):
    return json.loads(run("gh", "api", path, cwd=cwd))


def release(repo):
    data = api(f"repos/{repo}/releases/latest")
    if data["draft"] or data["prerelease"]:
        raise ValueError(f"Expected a stable release from {repo}")
    return data


def download(url):
    request = urllib.request.Request(url, headers={"User-Agent": "VelocityCopy dependency updater"})
    with urllib.request.urlopen(request, timeout=30) as response:
        return response.read()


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


def resolve():
    workflows = {str(path.relative_to(ROOT)): path.read_text() for path in sorted(
        (ROOT / ".github/workflows").glob("*.yml")
    )}
    before = {**workflows, PROJECT: (ROOT / PROJECT).read_text()}
    after = {**before, PROJECT: project_update(before[PROJECT])}
    cmake_update(workflows, after)
    for action in sorted(ACTIONS):
        tag = release(action)["tag_name"]
        if not re.fullmatch(r"v[0-9]+(?:\.[0-9]+){0,3}", tag):
            raise ValueError(f"Unexpected stable tag for {action}: {tag}")
        sha = api(f"repos/{action}/commits/{tag}")["sha"]
        if not re.fullmatch(r"[0-9a-f]{40}", sha):
            raise ValueError(f"Invalid commit SHA for {action}")
        pattern = rf"(?m)(uses: {re.escape(action)}@)([a-f0-9]{{40}}|v[0-9.]+)(?: +# (v[0-9.]+))?$"

        def pin(match):
            current = match[3] or match[2]
            if match[2] == sha or (current.startswith("v") and numbers(current) > numbers(tag)):
                return match[0]
            return f"{match[1]}{sha} # {tag}"

        for path in workflows:
            after[path] = re.sub(pattern, pin, after[path])
    return {path: (before[path], text) for path, text in after.items() if before[path] != text}


def submit(patch):
    owner = api("user")
    if owner["login"] != REPO.split("/")[0]:
        raise ValueError("Sign in to GitHub CLI as the repository owner to open the update PR")
    base = run("git", "rev-parse", "HEAD")
    if api(f"repos/{REPO}/git/ref/heads/main")["object"]["sha"] != base:
        raise ValueError("Run from the latest main commit")
    branch = "maintenance/dependencies-" + hashlib.sha256((base + patch).encode()).hexdigest()[:12]
    query = ("gh", "pr", "list", "--repo", REPO, "--head", branch, "--json", "url", "--jq", ".[0].url // empty")
    if existing := run(*query):
        print(existing)
        return
    with tempfile.TemporaryDirectory(prefix="velocitycopy-dependencies-") as directory:
        run("git", "worktree", "add", "--detach", directory, base)
        try:
            subprocess.run(["git", "apply", "--index", "-"], cwd=directory, input=patch, text=True, check=True)
            run("git", "-c", f"user.name={owner['login']}", "-c",
                f"user.email={owner['id']}+{owner['login']}@users.noreply.github.com",
                "-c", "commit.gpgsign=false", "commit", "-m", "Update stable VelocityCopy dependencies", cwd=directory)
            remote = f"https://github.com/{REPO}.git"
            ref = f"refs/heads/{branch}"
            if run("git", "ls-remote", remote, ref, cwd=directory):
                run("git", "fetch", remote, ref, cwd=directory)
                if run("git", "rev-parse", "FETCH_HEAD^{tree}", cwd=directory) != run(
                    "git", "rev-parse", "HEAD^{tree}", cwd=directory
                ):
                    raise ValueError(f"Existing update branch has unexpected content: {branch}")
            else:
                run("git", "-c", "credential.helper=", "-c", "credential.helper=!gh auth git-credential",
                    "push", remote, f"HEAD:{ref}", cwd=directory)
            print(run("gh", "pr", "create", "--repo", REPO, "--base", "main", "--head", branch,
                      "--title", "Update stable VelocityCopy dependencies",
                      "--body", "Stable dependency pins resolved from upstream sources. Validate Windows CI and Windows Package before merging."))
        finally:
            run("git", "worktree", "remove", directory)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--apply", action="store_true", help="write updates into the clean local checkout")
    modes.add_argument("--submit", action="store_true", help="open a dependency PR from the latest main")
    args = parser.parse_args()
    if run("git", "status", "--porcelain"):
        raise ValueError("Use a clean checkout to calculate dependency updates")
    changes = resolve()
    patch = "".join("".join(difflib.unified_diff(old.splitlines(True), new.splitlines(True),
                    fromfile=f"a/{path}", tofile=f"b/{path}")) for path, (old, new) in changes.items())
    if not changes:
        print("All managed dependencies are current.", file=sys.stderr)
    elif args.submit:
        submit(patch)
    elif args.apply:
        for path, (_, text) in changes.items():
            (ROOT / path).write_text(text)
    else:
        print(patch, end="")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"Dependency update failed: {error}") from error
